/*
 * (C) 2018-2026 see Authors.txt
 *
 * RIFE frame interpolation property dialog.
 */

#include "stdafx.h"
#include "resource.h"
#include "RifeSettingsDialog.h"
#include "NvidiaMaxineVSR.h"
#include "SettingsDialogTheme.h"

#include <algorithm>
#include <format>

namespace {

std::wstring FormatMilli(uint32_t value)
{
	if (!value) {
		return {};
	}
	const uint32_t whole = value / 1000;
	const uint32_t fraction = value % 1000;
	if (!fraction) {
		return std::to_wstring(whole);
	}
	std::wstring result = std::format(L"{}.{:03}", whole, fraction);
	while (result.back() == L'0') {
		result.pop_back();
	}
	return result;
}

bool ParseUnsignedText(HWND hwnd, int id, uint32_t limit, uint32_t& value)
{
	wchar_t text[32] = {};
	GetDlgItemTextW(hwnd, id, text, static_cast<int>(std::size(text)));
	if (!*text) {
		value = 0;
		return true;
	}
	uint64_t parsed = 0;
	for (const wchar_t* p = text; *p; ++p) {
		if (*p < L'0' || *p > L'9') {
			return false;
		}
		parsed = parsed * 10 + static_cast<uint32_t>(*p - L'0');
		if (parsed > limit) {
			return false;
		}
	}
	value = static_cast<uint32_t>(parsed);
	return true;
}

bool ParseMilliText(HWND hwnd, int id, uint32_t limit, uint32_t& value)
{
	wchar_t text[32] = {};
	GetDlgItemTextW(hwnd, id, text, static_cast<int>(std::size(text)));
	if (!*text) {
		value = 0;
		return true;
	}

	uint64_t whole = 0;
	uint32_t fraction = 0;
	uint32_t fractionDigits = 0;
	bool decimal = false;
	for (const wchar_t* p = text; *p; ++p) {
		if (*p == L'.' && !decimal) {
			decimal = true;
			continue;
		}
		if (*p < L'0' || *p > L'9') {
			return false;
		}
		const uint32_t digit = static_cast<uint32_t>(*p - L'0');
		if (!decimal) {
			whole = whole * 10 + digit;
			if (whole > limit / 1000 + 1) {
				return false;
			}
		}
		else {
			if (fractionDigits >= 3) {
				return false;
			}
			fraction = fraction * 10 + digit;
			++fractionDigits;
		}
	}
	if (decimal && fractionDigits == 0) {
		return false;
	}
	while (fractionDigits < 3) {
		fraction *= 10;
		++fractionDigits;
	}
	const uint64_t milli = whole * 1000 + fraction;
	if (milli > limit) {
		return false;
	}
	value = static_cast<uint32_t>(milli);
	return true;
}

void SetOptionalUInt(HWND hwnd, int id, uint32_t value)
{
	const std::wstring text = value ? std::to_wstring(value) : std::wstring();
	SetDlgItemTextW(hwnd, id, text.c_str());
}

void SetMilli(HWND hwnd, int id, uint32_t value)
{
	const std::wstring text = FormatMilli(value);
	SetDlgItemTextW(hwnd, id, text.c_str());
}

std::wstring FormatRange(uint32_t minimum, uint32_t maximum, bool milli)
{
	auto Format = [milli](uint32_t value) {
		return milli ? FormatMilli(value) : std::to_wstring(value);
	};
	if (!minimum && !maximum) {
		return L"any";
	}
	if (!minimum) {
		return std::format(L"\u2264{}", Format(maximum));
	}
	if (!maximum) {
		return std::format(L"\u2265{}", Format(minimum));
	}
	if (minimum == maximum) {
		return Format(minimum);
	}
	return std::format(L"{}-{}", Format(minimum), Format(maximum));
}

std::wstring FormatRule(const RifeRateRule& rule, uint32_t index)
{
	std::wstring action;
	if (rule.off) {
		action = L"off";
	}
	else if (rule.maxMultiplierMilli || rule.maxOutputFpsMilli) {
		action = L"max ";
		if (rule.maxMultiplierMilli) {
			action += FormatMilli(rule.maxMultiplierMilli) + L"x";
		}
		if (rule.maxOutputFpsMilli) {
			if (rule.maxMultiplierMilli) {
				action += L", ";
			}
			action += FormatMilli(rule.maxOutputFpsMilli) + L" fps";
		}
	}
	else {
		action = L"uncapped";
	}
	return std::format(L"{}{}. L {} / S {} / {} fps -> {}",
		rule.enabled ? L"" : L"[disabled] ", index + 1,
		FormatRange(rule.minLongEdge, rule.maxLongEdge, false),
		FormatRange(rule.minShortEdge, rule.maxShortEdge, false),
		FormatRange(rule.minFpsMilli, rule.maxFpsMilli, true), action);
}

void AddComboItem(HWND hwnd, int id, LPCWSTR label, LONG_PTR data)
{
	const LRESULT index = SendDlgItemMessageW(hwnd, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
	if (index != CB_ERR) {
		SendDlgItemMessageW(hwnd, id, CB_SETITEMDATA, index, data);
	}
}

void PopulateCombo(HWND hwnd, int id, std::initializer_list<std::pair<LPCWSTR, LONG_PTR>> items)
{
	SendDlgItemMessageW(hwnd, id, CB_RESETCONTENT, 0, 0);
	for (const auto& [label, data] : items) {
		AddComboItem(hwnd, id, label, data);
	}
}

LONG_PTR ComboValue(HWND hwnd, int id)
{
	const LRESULT index = SendDlgItemMessageW(hwnd, id, CB_GETCURSEL, 0, 0);
	if (index == CB_ERR) {
		return CB_ERR;
	}
	return SendDlgItemMessageW(hwnd, id, CB_GETITEMDATA, index, 0);
}

void SelectComboValue(HWND hwnd, int id, LONG_PTR value)
{
	const LRESULT count = SendDlgItemMessageW(hwnd, id, CB_GETCOUNT, 0, 0);
	if (count == CB_ERR) {
		return;
	}
	for (LRESULT i = 0; i < count; ++i) {
		if (SendDlgItemMessageW(hwnd, id, CB_GETITEMDATA, i, 0) == value) {
			SendDlgItemMessageW(hwnd, id, CB_SETCURSEL, i, 0);
			return;
		}
	}
}

void UpdateRuleButtons(HWND hwnd)
{
	const LRESULT selected = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCURSEL, 0, 0);
	const LRESULT count = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCOUNT, 0, 0);
	const BOOL hasSelection = selected != LB_ERR;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_EDIT), hasSelection);
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_REMOVE), hasSelection);
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_UP), hasSelection && selected > 0);
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_DOWN),
		hasSelection && count != LB_ERR && selected + 1 < count);
}

void RefreshRuleList(HWND hwnd, const RifeRateRules& rules, int preferredSelection = -1)
{
	SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_RESETCONTENT, 0, 0);
	for (uint32_t i = 0; i < rules.count; ++i) {
		const std::wstring label = FormatRule(rules.rules[i], i);
		SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_ADDSTRING, 0,
			reinterpret_cast<LPARAM>(label.c_str()));
	}
	if (rules.count) {
		const int selection = preferredSelection >= 0
			? std::min(preferredSelection, static_cast<int>(rules.count) - 1)
			: 0;
		SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_SETCURSEL, selection, 0);
	}
	UpdateRuleButtons(hwnd);
}

bool MoveSelectedRule(HWND hwnd, RifeRateRules& rules, int direction)
{
	const LRESULT selected = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCURSEL, 0, 0);
	if (selected == LB_ERR || static_cast<uint32_t>(selected) >= rules.count) {
		return false;
	}

	const int destination = static_cast<int>(selected) + direction;
	if (destination < 0 || destination >= static_cast<int>(rules.count)) {
		return false;
	}

	std::swap(rules.rules[static_cast<size_t>(selected)], rules.rules[static_cast<size_t>(destination)]);
	RefreshRuleList(hwnd, rules, destination);
	return true;
}

void EnableRuleCapControls(HWND hwnd)
{
	const BOOL enabled = IsDlgButtonChecked(hwnd, IDC_RIFE_RULE_OFF) != BST_CHECKED;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_MAX_MULTIPLIER), enabled);
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_RULE_MAX_OUTPUT_FPS), enabled);
}

void SetRuleControls(HWND hwnd, const RifeRateRule& rule)
{
	CheckDlgButton(hwnd, IDC_RIFE_RULE_ENABLED, rule.enabled ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_RULE_OFF, rule.off ? BST_CHECKED : BST_UNCHECKED);
	SetOptionalUInt(hwnd, IDC_RIFE_RULE_MIN_LONG, rule.minLongEdge);
	SetOptionalUInt(hwnd, IDC_RIFE_RULE_MAX_LONG, rule.maxLongEdge);
	SetOptionalUInt(hwnd, IDC_RIFE_RULE_MIN_SHORT, rule.minShortEdge);
	SetOptionalUInt(hwnd, IDC_RIFE_RULE_MAX_SHORT, rule.maxShortEdge);
	SetMilli(hwnd, IDC_RIFE_RULE_MIN_FPS, rule.minFpsMilli);
	SetMilli(hwnd, IDC_RIFE_RULE_MAX_FPS, rule.maxFpsMilli);
	SetMilli(hwnd, IDC_RIFE_RULE_MAX_MULTIPLIER, rule.maxMultiplierMilli);
	SetMilli(hwnd, IDC_RIFE_RULE_MAX_OUTPUT_FPS, rule.maxOutputFpsMilli);
	EnableRuleCapControls(hwnd);
}

bool ReadRuleControls(HWND hwnd, RifeRateRule& rule)
{
	RifeRateRule candidate = rule;
	candidate.enabled = IsDlgButtonChecked(hwnd, IDC_RIFE_RULE_ENABLED) == BST_CHECKED;
	candidate.off = IsDlgButtonChecked(hwnd, IDC_RIFE_RULE_OFF) == BST_CHECKED;
	if (!ParseUnsignedText(hwnd, IDC_RIFE_RULE_MIN_LONG, RifeRateRulesMaxDimension, candidate.minLongEdge)
			|| !ParseUnsignedText(hwnd, IDC_RIFE_RULE_MAX_LONG, RifeRateRulesMaxDimension, candidate.maxLongEdge)
			|| !ParseUnsignedText(hwnd, IDC_RIFE_RULE_MIN_SHORT, RifeRateRulesMaxDimension, candidate.minShortEdge)
			|| !ParseUnsignedText(hwnd, IDC_RIFE_RULE_MAX_SHORT, RifeRateRulesMaxDimension, candidate.maxShortEdge)
			|| !ParseMilliText(hwnd, IDC_RIFE_RULE_MIN_FPS, RifeRateRulesMaxFpsMilli, candidate.minFpsMilli)
			|| !ParseMilliText(hwnd, IDC_RIFE_RULE_MAX_FPS, RifeRateRulesMaxFpsMilli, candidate.maxFpsMilli)
			|| !ParseMilliText(hwnd, IDC_RIFE_RULE_MAX_MULTIPLIER, RifeRateRulesMaxMultiplierMilli, candidate.maxMultiplierMilli)
			|| !ParseMilliText(hwnd, IDC_RIFE_RULE_MAX_OUTPUT_FPS, RifeRateRulesMaxFpsMilli, candidate.maxOutputFpsMilli)
			|| !ValidateRifeRateRule(candidate)) {
		MessageBoxW(hwnd,
			L"Enter valid inclusive source ranges. FPS and multiplier values may use up to three decimals; multiplier caps must be at least 1x.",
			L"RIFE playback rule", MB_OK | MB_ICONERROR);
		return false;
	}
	rule = candidate;
	return true;
}

constexpr SettingsTooltip kRuleTooltips[] = {
	{IDC_RIFE_RULE_ENABLED, L"Use this rule. A disabled rule is kept but never matches."},
	{IDC_RIFE_RULE_OFF, L"Turn RIFE off for video this rule matches, instead of capping it."},
	{IDC_RIFE_RULE_MIN_LONG, L"Smallest width of the video's longer side to match, in pixels. Blank means no minimum."},
	{IDC_RIFE_RULE_MAX_LONG, L"Largest width of the video's longer side to match, in pixels. Blank means no maximum."},
	{IDC_RIFE_RULE_MIN_SHORT, L"Smallest size of the video's shorter side to match, in pixels. Blank means no minimum."},
	{IDC_RIFE_RULE_MAX_SHORT, L"Largest size of the video's shorter side to match, in pixels. Blank means no maximum."},
	{IDC_RIFE_RULE_MIN_FPS, L"Lowest source frame rate to match. Blank means no minimum."},
	{IDC_RIFE_RULE_MAX_FPS, L"Highest source frame rate to match. Blank means no maximum."},
	{IDC_RIFE_RULE_MAX_MULTIPLIER, L"Never multiply matching video's frame rate by more than this."},
	{IDC_RIFE_RULE_MAX_OUTPUT_FPS, L"Never output matching video above this frame rate."},
};

constexpr SettingsTooltip kRifeTooltips[] = {
	{IDC_RIFE_MODE, L"How many frames to show. To screen matches the display's refresh rate, Movie multiplies the source's frame rate, and the others aim for a fixed rate. Audio and source timing don't change."},
	{IDC_RIFE_CUSTOM_FPS, L"The frame rate to aim for when the interpolation rate is Custom."},
	{IDC_RIFE_HOLD_LONG_GAPS, L"Hold the earlier source frame across gaps of 100 ms or more. Interpolation resumes after the next source frame."},
	{IDC_RIFE_HOLD_FAST_MOTION, L"Hold the earlier source frame, instead of generating blurred in-between frames, when part of the picture moves farther between source frames than this share of the picture's width, or changes in ways the motion search cannot follow. Fast moments stutter instead of smearing. Ctrl+J shows the measured motion. Uses SVPflow1 motion analysis whichever scene detection is selected."},
	{IDC_RIFE_FAST_MOTION_LIMIT, L"Displacement between two source frames, as a percent of picture width, that the fastest-moving 2% of the picture must reach to hold. Lower holds more often. 1 to 50."},
	{IDC_RIFE_FLOW_REUSE, L"Estimates motion once per source pair instead of once per generated frame, which is much faster. Motion within a pair becomes a straight line. Coarse still refines each frame; Retime is fastest, but very fast or repetitive motion can jump. Needs 4.25 Lite and Feature reuse."},
	{IDC_RIFE_GPU_THREADS, L"How many source pairs RIFE can work on at once. More uses more VRAM, and adds little speed once the GPU is fully busy."},
	{IDC_RIFE_MODEL, L"Select one interpolation model. RIFE 4.25 Lite is the fastest RIFE option and the only one with Flow reuse. Maxine Frame Generation appears for supported Ada and Blackwell GPUs."},
	{IDC_RIFE_GPU, L"Which NVIDIA GPU runs RIFE. Auto suits a single-GPU system. The number may differ from Task Manager's."},
	{IDC_RIFE_PROCESSING_RESOLUTION, L"The size RIFE works at. Source resolution keeps all detail. Match displayed size and Custom limit work smaller when they can, trading detail for speed."},
	{IDC_RIFE_PROCESSING_LIMIT, L"The largest short edge RIFE works at when the processing size is Custom limit, in pixels."},
	{IDC_RIFE_VSR_FIRST, L"When RTX VSR is on and the video is smaller than your monitor, VSR upscales each source frame to the monitor size and RIFE interpolates the upscaled frames. Sharper than upscaling RIFE's output, but RIFE works at monitor size, which costs more on 1440p and 4K monitors. Applies with Source resolution processing, and not when Maxine is selected."},
	{IDC_RIFE_OUTPUT_SHARPEN, L"Apply mild sharpening after the final SDR shader resize of RIFE frames. Adds one pixel-shader pass at the displayed size."},
	{IDC_RIFE_PERFORMANCE_BOOST, L"Builds and caches an engine for each resolution instead of one that handles any size. Faster, but the first play at a new resolution waits for the build."},
	{IDC_RIFE_PRESERVE_PRECISION, L"Keeps more than 8 bits through RIFE when the source and conversion path have them. Uses more memory and bandwidth."},
	{IDC_RIFE_FEATURE_REUSE, L"Reads each source pair's images once instead of once per generated frame. The picture stays the same apart from rounding, and it is faster and uses less VRAM. Available on 4.15 Lite and 4.25 Lite. The first use at a size builds an engine."},
	{IDC_RIFE_SCENE_DETECTION, L"How RIFE spots a cut, so it doesn't morph one scene into the next. SVPflow1 and NVOF use motion vectors, and Image comparison compares the pictures."},
	{IDC_RIFE_SCENE_THRESHOLD, L"How different two frames must be to count as a cut when using Image comparison. Lower detects more cuts."},
	{IDC_RIFE_SCENE_PROCESSING, L"What to show across a detected cut, in place of generated frames: repeat a frame, or blend the two either side of the cut."},
	{IDC_RIFE_DUPLICATE_REMOVAL, L"For video where every other frame is a repeat. Removing those lets RIFE generate real motion in their place."},
	{IDC_RIFE_RULES_ENABLED, L"Apply the rules below, which change RIFE's rate or turn it off depending on the video."},
	{IDC_RIFE_RULES_LIST, L"Rules are checked from the top, and the first enabled rule that matches wins."},
	{IDC_RIFE_RULE_ADD, L"Add a new rule."},
	{IDC_RIFE_RULE_EDIT, L"Edit the selected rule."},
	{IDC_RIFE_RULE_REMOVE, L"Remove the selected rule."},
	{IDC_RIFE_RULE_UP, L"Check the selected rule earlier."},
	{IDC_RIFE_RULE_DOWN, L"Check the selected rule later."},
	{IDC_RIFE_RULE_EXAMPLE, L"Replace the rules with an example set and turn them on. Nothing is saved until you press OK."},
	{IDC_BUTTON_RIFE_DEFAULTS, L"Put these settings back to their defaults. Nothing is saved until you press OK."},
	{IDC_DETAILED_STATS, L"Adds RIFE's timing and engine details to the Ctrl+J statistics."},
};

INT_PTR CALLBACK RuleDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	auto* rule = reinterpret_cast<RifeRateRule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	switch (message) {
	case WM_INITDIALOG:
		rule = reinterpret_cast<RifeRateRule*>(lParam);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(rule));
		AddSettingsTooltips(hwnd, kRuleTooltips);
		InitializeSettingsDialogTheme(hwnd);
		SetRuleControls(hwnd, *rule);
		return TRUE;
	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case IDC_RIFE_RULE_OFF:
			if (HIWORD(wParam) == BN_CLICKED) {
				EnableRuleCapControls(hwnd);
				return TRUE;
			}
			break;
		case IDOK:
			if (ReadRuleControls(hwnd, *rule)) {
				EndDialog(hwnd, IDOK);
			}
			return TRUE;
		case IDCANCEL:
			EndDialog(hwnd, IDCANCEL);
			return TRUE;
		}
		break;
	}
	return FALSE;
}

bool ShowRuleEditor(HWND parent, RifeRateRule& rule)
{
	RifeRateRule candidate = rule;
	const HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
	const INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_RIFE_RATE_RULE),
		parent, RuleDialogProc, reinterpret_cast<LPARAM>(&candidate));
	if (result != IDOK) {
		return false;
	}
	rule = candidate;
	return true;
}

void CopyRifeSettings(Settings_t& dst, const Settings_t& src)
{
	dst.iRifeMode = src.iRifeMode;
	dst.iRifeCustomFps = src.iRifeCustomFps;
	dst.iRifeGpuThreads = src.iRifeGpuThreads;
	dst.iRifeModel = src.iRifeModel;
	dst.iRifeGPU = src.iRifeGPU;
	dst.bRifePerformanceBoost = src.bRifePerformanceBoost;
	dst.bRifePreservePrecision = src.bRifePreservePrecision;
	dst.bRifeFeatureReuse = src.bRifeFeatureReuse;
	dst.iRifeFlowReuse = src.iRifeFlowReuse;
	dst.bRifeVsrFirst = src.bRifeVsrFirst;
	dst.bRifeOutputSharpen = src.bRifeOutputSharpen;
	dst.bRifeHoldLongGaps = src.bRifeHoldLongGaps;
	dst.bRifeHoldFastMotion = src.bRifeHoldFastMotion;
	dst.iRifeFastMotionLimit = src.iRifeFastMotionLimit;
	dst.iRifeProcessingResolution = src.iRifeProcessingResolution;
	dst.iRifeProcessingLimit = src.iRifeProcessingLimit;
	dst.iRifeSceneDetection = src.iRifeSceneDetection;
	dst.iRifeSceneThreshold = src.iRifeSceneThreshold;
	dst.iRifeSceneProcessing = src.iRifeSceneProcessing;
	dst.iRifeDuplicateRemoval = src.iRifeDuplicateRemoval;
	dst.rifeRules = src.rifeRules;
	dst.bDetailedStats = src.bDetailedStats;
}

bool RifeSettingsEqual(const Settings_t& a, const Settings_t& b)
{
	return a.iRifeMode == b.iRifeMode
		&& a.iRifeCustomFps == b.iRifeCustomFps
		&& a.iRifeGpuThreads == b.iRifeGpuThreads
		&& a.iRifeModel == b.iRifeModel
		&& a.iRifeGPU == b.iRifeGPU
		&& a.bRifePreservePrecision == b.bRifePreservePrecision
		&& a.bRifeFeatureReuse == b.bRifeFeatureReuse
		&& a.iRifeFlowReuse == b.iRifeFlowReuse
		&& a.bRifeVsrFirst == b.bRifeVsrFirst
		&& a.bRifeOutputSharpen == b.bRifeOutputSharpen
		&& a.bRifeHoldLongGaps == b.bRifeHoldLongGaps
		&& a.bRifeHoldFastMotion == b.bRifeHoldFastMotion
		&& a.iRifeFastMotionLimit == b.iRifeFastMotionLimit
		&& a.bRifePerformanceBoost == b.bRifePerformanceBoost
		&& a.iRifeProcessingResolution == b.iRifeProcessingResolution
		&& a.iRifeProcessingLimit == b.iRifeProcessingLimit
		&& a.iRifeSceneDetection == b.iRifeSceneDetection
		&& a.iRifeSceneThreshold == b.iRifeSceneThreshold
		&& a.iRifeSceneProcessing == b.iRifeSceneProcessing
		&& a.iRifeDuplicateRemoval == b.iRifeDuplicateRemoval
		&& a.rifeRules == b.rifeRules
		&& a.bDetailedStats == b.bDetailedStats;
}

void EnableControls(HWND hwnd)
{
	const LONG_PTR mode = ComboValue(hwnd, IDC_RIFE_MODE);
	const BOOL enabled = mode != RIFE_MODE_Disabled;
	const BOOL custom = enabled && mode == RIFE_MODE_Custom;

	EnableWindow(GetDlgItem(hwnd, IDC_STATIC_RIFE_CUSTOM_FPS), custom);
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_CUSTOM_FPS), custom);
	for (const int id : {
		IDC_RIFE_GPU_THREADS,
		IDC_RIFE_MODEL,
		IDC_RIFE_GPU,
		IDC_RIFE_PERFORMANCE_BOOST,
		IDC_RIFE_PRESERVE_PRECISION,
		IDC_RIFE_VSR_FIRST,
		IDC_RIFE_OUTPUT_SHARPEN,
		IDC_RIFE_HOLD_LONG_GAPS,
		IDC_RIFE_HOLD_FAST_MOTION,
		IDC_RIFE_PROCESSING_RESOLUTION,
		IDC_RIFE_SCENE_DETECTION,
		IDC_RIFE_SCENE_PROCESSING,
		IDC_RIFE_DUPLICATE_REMOVAL,
	}) {
		EnableWindow(GetDlgItem(hwnd, id), enabled);
	}
	const auto model = ComboValue(hwnd, IDC_RIFE_MODEL);
	if (model == RIFE_MODEL_MAXINE) {
		for (const int id : {IDC_RIFE_GPU_THREADS, IDC_RIFE_PERFORMANCE_BOOST, IDC_RIFE_PRESERVE_PRECISION}) {
			EnableWindow(GetDlgItem(hwnd, id), FALSE);
		}
	}
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_FEATURE_REUSE), enabled
		&& RifeModelSupportsFeatureReuse(static_cast<int>(model)));
	const BOOL flowReuseEnabled = enabled && RifeModelSupportsFlowReuse(static_cast<int>(model))
		&& IsDlgButtonChecked(hwnd, IDC_RIFE_FEATURE_REUSE) == BST_CHECKED;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_FLOW_REUSE), flowReuseEnabled);
	EnableWindow(GetDlgItem(hwnd, IDC_STATIC_RIFE_FLOW_REUSE), flowReuseEnabled);
	const BOOL imageEnabled = enabled && ComboValue(hwnd, IDC_RIFE_SCENE_DETECTION) == RIFE_SCENE_Image;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_SCENE_THRESHOLD), imageEnabled);
	EnableWindow(GetDlgItem(hwnd, IDC_STATIC_RIFE_SCENE_THRESHOLD), imageEnabled);
	const BOOL limitEnabled = enabled && ComboValue(hwnd, IDC_RIFE_PROCESSING_RESOLUTION) == RIFE_RESOLUTION_Limit;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_PROCESSING_LIMIT), limitEnabled);
	EnableWindow(GetDlgItem(hwnd, IDC_STATIC_RIFE_PROCESSING_LIMIT), limitEnabled);
	const BOOL fastMotionEnabled = enabled && IsDlgButtonChecked(hwnd, IDC_RIFE_HOLD_FAST_MOTION) == BST_CHECKED;
	EnableWindow(GetDlgItem(hwnd, IDC_RIFE_FAST_MOTION_LIMIT), fastMotionEnabled);
	EnableWindow(GetDlgItem(hwnd, IDC_STATIC_RIFE_FAST_MOTION), fastMotionEnabled);
}

void PopulateInterpolationModels(HWND hwnd, int gpu, int model)
{
	PopulateCombo(hwnd, IDC_RIFE_MODEL, {
		{L"RIFE 4.25 Lite", RIFE_MODEL_425_LITE},
		{L"RIFE 4.4", RIFE_MODEL_44},
		{L"RIFE 4.6", RIFE_MODEL_46},
		{L"RIFE 4.15 Lite", RIFE_MODEL_415_LITE},
	});
	if (MaxineSupportsFrameGeneration(gpu)) {
		const auto index = SendDlgItemMessageW(hwnd, IDC_RIFE_MODEL, CB_ADDSTRING, 0,
			reinterpret_cast<LPARAM>(L"Maxine Frame Generation"));
		if (index >= 0) SendDlgItemMessageW(hwnd, IDC_RIFE_MODEL, CB_SETITEMDATA, index, RIFE_MODEL_MAXINE);
	} else if (model == RIFE_MODEL_MAXINE) {
		model = RIFE_MODEL_425_LITE;
	}
	SelectComboValue(hwnd, IDC_RIFE_MODEL, model);
}

void SetControls(HWND hwnd, const Settings_t& settings)
{
	SelectComboValue(hwnd, IDC_RIFE_MODE, settings.iRifeMode);
	SetDlgItemInt(hwnd, IDC_RIFE_CUSTOM_FPS, settings.iRifeCustomFps, FALSE);
	SelectComboValue(hwnd, IDC_RIFE_GPU_THREADS, settings.iRifeGpuThreads);
	PopulateInterpolationModels(hwnd, settings.iRifeGPU, settings.iRifeModel);
	SelectComboValue(hwnd, IDC_RIFE_GPU, settings.iRifeGPU);
	SelectComboValue(hwnd, IDC_RIFE_PROCESSING_RESOLUTION, settings.iRifeProcessingResolution);
	SetDlgItemInt(hwnd, IDC_RIFE_PROCESSING_LIMIT, settings.iRifeProcessingLimit, FALSE);
	CheckDlgButton(hwnd, IDC_RIFE_PERFORMANCE_BOOST,
		settings.bRifePerformanceBoost ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_PRESERVE_PRECISION, settings.bRifePreservePrecision ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_FEATURE_REUSE, settings.bRifeFeatureReuse ? BST_CHECKED : BST_UNCHECKED);
	SelectComboValue(hwnd, IDC_RIFE_FLOW_REUSE, settings.iRifeFlowReuse);
	CheckDlgButton(hwnd, IDC_RIFE_VSR_FIRST, settings.bRifeVsrFirst ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_OUTPUT_SHARPEN, settings.bRifeOutputSharpen ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_HOLD_LONG_GAPS, settings.bRifeHoldLongGaps ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(hwnd, IDC_RIFE_HOLD_FAST_MOTION, settings.bRifeHoldFastMotion ? BST_CHECKED : BST_UNCHECKED);
	SetDlgItemInt(hwnd, IDC_RIFE_FAST_MOTION_LIMIT, settings.iRifeFastMotionLimit, FALSE);
	CheckDlgButton(hwnd, IDC_DETAILED_STATS,
		settings.bDetailedStats ? BST_CHECKED : BST_UNCHECKED);
	SelectComboValue(hwnd, IDC_RIFE_SCENE_DETECTION, settings.iRifeSceneDetection);
	SetDlgItemInt(hwnd, IDC_RIFE_SCENE_THRESHOLD, settings.iRifeSceneThreshold, FALSE);
	SelectComboValue(hwnd, IDC_RIFE_SCENE_PROCESSING, settings.iRifeSceneProcessing);
	SelectComboValue(hwnd, IDC_RIFE_DUPLICATE_REMOVAL, settings.iRifeDuplicateRemoval);
	CheckDlgButton(hwnd, IDC_RIFE_RULES_ENABLED,
		settings.rifeRules.enabled ? BST_CHECKED : BST_UNCHECKED);
	RefreshRuleList(hwnd, settings.rifeRules);
	EnableControls(hwnd);
}

void InitializeDialog(HWND hwnd, const Settings_t& settings)
{
	SetDlgItemTextW(hwnd, IDC_RIFE_RULE_UP, L"\u2191");
	SetDlgItemTextW(hwnd, IDC_RIFE_RULE_DOWN, L"\u2193");
	PopulateCombo(hwnd, IDC_RIFE_MODE, {
		{L"Disabled", RIFE_MODE_Disabled},
		{L"To screen", RIFE_MODE_ToScreen},
		{L"Movie x2", RIFE_MODE_Movie2x},
		{L"Movie x2\u00BD", RIFE_MODE_Movie2_5x},
		{L"Movie x3", RIFE_MODE_Movie3x},
		{L"Movie x4", RIFE_MODE_Movie4x},
		{L"Movie x5", RIFE_MODE_Movie5x},
		{L"60 fps", RIFE_MODE_Fixed60},
		{L"72 fps", RIFE_MODE_Fixed72},
		{L"90 fps", RIFE_MODE_Fixed90},
		{L"120 fps", RIFE_MODE_Fixed120},
		{L"Custom", RIFE_MODE_Custom},
	});
	PopulateCombo(hwnd, IDC_RIFE_GPU_THREADS, {
		{L"1", 1}, {L"2", 2}, {L"3", 3},
	});
	PopulateCombo(hwnd, IDC_RIFE_GPU, {
		{L"Auto", RIFE_GPU_Auto},
		{L"GPU 0", 0}, {L"GPU 1", 1}, {L"GPU 2", 2}, {L"GPU 3", 3},
		{L"GPU 4", 4}, {L"GPU 5", 5}, {L"GPU 6", 6}, {L"GPU 7", 7},
	});
	PopulateCombo(hwnd, IDC_RIFE_FLOW_REUSE, {
		{L"Off", RIFE_FLOW_REUSE_Off},
		{L"Coarse (faster)", RIFE_FLOW_REUSE_Coarse},
		{L"Retime (fastest)", RIFE_FLOW_REUSE_Retime},
	});
	PopulateCombo(hwnd, IDC_RIFE_SCENE_DETECTION, {
		{L"SVPflow1 motion vectors", RIFE_SCENE_SVPflow1},
		{L"NVOF motion vectors", RIFE_SCENE_NVOF},
		{L"Image comparison", RIFE_SCENE_Image},
		{L"Disabled", RIFE_SCENE_Disabled},
	});
	PopulateCombo(hwnd, IDC_RIFE_PROCESSING_RESOLUTION, {
		{L"Source resolution", RIFE_RESOLUTION_Source},
		{L"Match displayed size", RIFE_RESOLUTION_Display},
		{L"Custom limit", RIFE_RESOLUTION_Limit},
	});
	PopulateCombo(hwnd, IDC_RIFE_SCENE_PROCESSING, {
		{L"Blend adjacent frames", RIFE_SCENE_PROCESS_Blend},
		{L"Repeat frame", RIFE_SCENE_PROCESS_Repeat},
	});
	PopulateCombo(hwnd, IDC_RIFE_DUPLICATE_REMOVAL, {
		{L"Do not remove", RIFE_DUPLICATES_Keep},
		{L"Remove every other frame", RIFE_DUPLICATES_RemoveEveryOther},
	});
	SetControls(hwnd, settings);
}

bool ReadControls(HWND hwnd, Settings_t& settings)
{
	settings.iRifeMode = static_cast<int>(ComboValue(hwnd, IDC_RIFE_MODE));
	settings.iRifeGpuThreads = static_cast<int>(ComboValue(hwnd, IDC_RIFE_GPU_THREADS));
	settings.iRifeModel = static_cast<int>(ComboValue(hwnd, IDC_RIFE_MODEL));
	settings.iRifeGPU = static_cast<int>(ComboValue(hwnd, IDC_RIFE_GPU));
	settings.bRifePreservePrecision = IsDlgButtonChecked(hwnd, IDC_RIFE_PRESERVE_PRECISION) == BST_CHECKED;
	settings.bRifeVsrFirst = IsDlgButtonChecked(hwnd, IDC_RIFE_VSR_FIRST) == BST_CHECKED;
	settings.bRifeOutputSharpen = IsDlgButtonChecked(hwnd, IDC_RIFE_OUTPUT_SHARPEN) == BST_CHECKED;
	settings.bRifeHoldLongGaps = IsDlgButtonChecked(hwnd, IDC_RIFE_HOLD_LONG_GAPS) == BST_CHECKED;
	settings.bRifeHoldFastMotion = IsDlgButtonChecked(hwnd, IDC_RIFE_HOLD_FAST_MOTION) == BST_CHECKED;
	BOOL fastMotionValid = FALSE;
	const UINT fastMotionLimit = GetDlgItemInt(hwnd, IDC_RIFE_FAST_MOTION_LIMIT, &fastMotionValid, FALSE);
	if (settings.bRifeHoldFastMotion && (!fastMotionValid
			|| fastMotionLimit < RIFE_FAST_MOTION_MIN || fastMotionLimit > RIFE_FAST_MOTION_MAX)) {
		MessageBoxW(hwnd, L"Enter a fast-motion limit from 1 to 50 percent of the picture width.",
			L"Frame interpolation settings", MB_OK | MB_ICONERROR);
		return false;
	}
	if (fastMotionValid) settings.iRifeFastMotionLimit = std::clamp(static_cast<int>(fastMotionLimit),
		RIFE_FAST_MOTION_MIN, RIFE_FAST_MOTION_MAX);
	settings.bRifeFeatureReuse = IsDlgButtonChecked(hwnd, IDC_RIFE_FEATURE_REUSE) == BST_CHECKED;
	settings.iRifeFlowReuse = static_cast<int>(ComboValue(hwnd, IDC_RIFE_FLOW_REUSE));
	settings.bRifePerformanceBoost = IsDlgButtonChecked(hwnd, IDC_RIFE_PERFORMANCE_BOOST) == BST_CHECKED;
	settings.iRifeProcessingResolution = static_cast<int>(ComboValue(hwnd, IDC_RIFE_PROCESSING_RESOLUTION));
	BOOL limitValid = FALSE;
	const UINT limit = GetDlgItemInt(hwnd, IDC_RIFE_PROCESSING_LIMIT, &limitValid, FALSE);
	if (settings.iRifeProcessingResolution == RIFE_RESOLUTION_Limit
			&& (!limitValid || limit < RifeProcessingLimitMin || limit > RifeProcessingLimitMax)) {
		MessageBoxW(hwnd, L"Enter a maximum short edge from 64 to 4320 pixels. Aspect ratio is preserved; smaller videos are not enlarged.",
			L"RIFE processing resolution", MB_OK | MB_ICONERROR);
		return false;
	}
	if (limitValid) settings.iRifeProcessingLimit = std::clamp(static_cast<int>(limit),
		RifeProcessingLimitMin, RifeProcessingLimitMax);
	settings.bDetailedStats = IsDlgButtonChecked(hwnd, IDC_DETAILED_STATS) == BST_CHECKED;
	settings.iRifeSceneDetection = static_cast<int>(ComboValue(hwnd, IDC_RIFE_SCENE_DETECTION));
	settings.iRifeSceneProcessing = static_cast<int>(ComboValue(hwnd, IDC_RIFE_SCENE_PROCESSING));
	settings.iRifeDuplicateRemoval = static_cast<int>(ComboValue(hwnd, IDC_RIFE_DUPLICATE_REMOVAL));
	settings.rifeRules.enabled = IsDlgButtonChecked(hwnd, IDC_RIFE_RULES_ENABLED) == BST_CHECKED;

	BOOL thresholdValid = FALSE;
	const UINT threshold = GetDlgItemInt(hwnd, IDC_RIFE_SCENE_THRESHOLD, &thresholdValid, FALSE);
	if (!thresholdValid || threshold > 100) {
		MessageBoxW(hwnd, L"Enter an image scene threshold from 0 to 100 percent.",
			L"Frame interpolation settings", MB_OK | MB_ICONERROR);
		return false;
	}
	settings.iRifeSceneThreshold = static_cast<int>(threshold);
	BOOL valid = FALSE;
	const UINT customFps = GetDlgItemInt(hwnd, IDC_RIFE_CUSTOM_FPS, &valid, FALSE);
	if (settings.iRifeMode == RIFE_MODE_Custom
			&& (!valid || customFps < RIFE_CUSTOM_FPS_MIN || customFps > RIFE_CUSTOM_FPS_MAX)) {
		MessageBoxW(hwnd, L"Enter a custom RIFE output rate from 24 to 240 fps.",
			L"Frame interpolation settings", MB_OK | MB_ICONERROR);
		return false;
	}
	if (valid) {
		settings.iRifeCustomFps = std::clamp(static_cast<int>(customFps),
			RIFE_CUSTOM_FPS_MIN, RIFE_CUSTOM_FPS_MAX);
	}
	if (!ValidateRifeRateRules(settings.rifeRules)) {
		MessageBoxW(hwnd, L"One or more RIFE playback rules are invalid.",
			L"Frame interpolation settings", MB_OK | MB_ICONERROR);
		return false;
	}
	return true;
}

INT_PTR CALLBACK DialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	auto* settings = reinterpret_cast<Settings_t*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

	switch (message) {
	case WM_INITDIALOG:
		settings = reinterpret_cast<Settings_t*>(lParam);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(settings));
		InitializeSettingsDialogTheme(hwnd);
		InitializeDialog(hwnd, *settings);
		AddSettingsTooltips(hwnd, kRifeTooltips);
		return TRUE;

	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case IDC_RIFE_GPU:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				PopulateInterpolationModels(hwnd, static_cast<int>(ComboValue(hwnd, IDC_RIFE_GPU)),
					static_cast<int>(ComboValue(hwnd, IDC_RIFE_MODEL)));
				EnableControls(hwnd);
				return TRUE;
			}
			break;
		case IDC_RIFE_MODE:
		case IDC_RIFE_MODEL:
		case IDC_RIFE_SCENE_DETECTION:
		case IDC_RIFE_PROCESSING_RESOLUTION:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				EnableControls(hwnd);
				return TRUE;
			}
			break;
		case IDC_RIFE_FEATURE_REUSE:
		case IDC_RIFE_HOLD_FAST_MOTION:
			if (HIWORD(wParam) == BN_CLICKED) {
				EnableControls(hwnd);
				return TRUE;
			}
			break;
		case IDC_BUTTON_RIFE_DEFAULTS:
			if (HIWORD(wParam) == BN_CLICKED) {
				Settings_t defaults;
				CopyRifeSettings(*settings, defaults);
				SetControls(hwnd, *settings);
				return TRUE;
			}
			break;
		case IDC_RIFE_RULES_LIST:
			if (HIWORD(wParam) == LBN_SELCHANGE) {
				UpdateRuleButtons(hwnd);
				return TRUE;
			}
			if (HIWORD(wParam) == LBN_DBLCLK) {
				const LRESULT selected = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCURSEL, 0, 0);
				if (selected != LB_ERR && static_cast<uint32_t>(selected) < settings->rifeRules.count
						&& ShowRuleEditor(hwnd, settings->rifeRules.rules[static_cast<uint32_t>(selected)])) {
					RefreshRuleList(hwnd, settings->rifeRules, static_cast<int>(selected));
				}
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_ADD:
			if (HIWORD(wParam) == BN_CLICKED) {
				if (settings->rifeRules.count >= settings->rifeRules.rules.size()) {
					MessageBoxW(hwnd, L"A maximum of 32 RIFE playback rules is supported.",
						L"Frame interpolation settings", MB_OK | MB_ICONINFORMATION);
					return TRUE;
				}
				RifeRateRule rule;
				if (ShowRuleEditor(hwnd, rule)) {
					const uint32_t index = settings->rifeRules.count++;
					settings->rifeRules.rules[index] = rule;
					RefreshRuleList(hwnd, settings->rifeRules, static_cast<int>(index));
				}
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_EDIT:
			if (HIWORD(wParam) == BN_CLICKED) {
				const LRESULT selected = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCURSEL, 0, 0);
				if (selected != LB_ERR && static_cast<uint32_t>(selected) < settings->rifeRules.count
						&& ShowRuleEditor(hwnd, settings->rifeRules.rules[static_cast<uint32_t>(selected)])) {
					RefreshRuleList(hwnd, settings->rifeRules, static_cast<int>(selected));
				}
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_REMOVE:
			if (HIWORD(wParam) == BN_CLICKED) {
				const LRESULT selected = SendDlgItemMessageW(hwnd, IDC_RIFE_RULES_LIST, LB_GETCURSEL, 0, 0);
				if (selected != LB_ERR && static_cast<uint32_t>(selected) < settings->rifeRules.count) {
					const uint32_t index = static_cast<uint32_t>(selected);
					for (uint32_t i = index + 1; i < settings->rifeRules.count; ++i) {
						settings->rifeRules.rules[i - 1] = settings->rifeRules.rules[i];
					}
					--settings->rifeRules.count;
					settings->rifeRules.rules[settings->rifeRules.count] = {};
					RefreshRuleList(hwnd, settings->rifeRules, static_cast<int>(index));
				}
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_UP:
			if (HIWORD(wParam) == BN_CLICKED) {
				MoveSelectedRule(hwnd, settings->rifeRules, -1);
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_DOWN:
			if (HIWORD(wParam) == BN_CLICKED) {
				MoveSelectedRule(hwnd, settings->rifeRules, 1);
				return TRUE;
			}
			break;
		case IDC_RIFE_RULE_EXAMPLE:
			if (HIWORD(wParam) == BN_CLICKED) {
				settings->rifeRules = MakeExampleRifeRateRules();
				CheckDlgButton(hwnd, IDC_RIFE_RULES_ENABLED, BST_CHECKED);
				RefreshRuleList(hwnd, settings->rifeRules);
				return TRUE;
			}
			break;
		case IDOK:
			if (ReadControls(hwnd, *settings)) {
				EndDialog(hwnd, IDOK);
			}
			return TRUE;
		case IDCANCEL:
			EndDialog(hwnd, IDCANCEL);
			return TRUE;
		}
		break;
	}
	return FALSE;
}

} // namespace

bool ShowRifeFrameInterpolationSettings(HWND parent, HINSTANCE instance, Settings_t& settings)
{
	Settings_t candidate = settings;
	const INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_FRAMEINTERPOLATION),
		parent, DialogProc, reinterpret_cast<LPARAM>(&candidate));
	if (result == -1) {
		MessageBoxW(parent, L"The frame interpolation settings window could not be opened.",
			L"MPC Video Renderer", MB_OK | MB_ICONERROR);
		return false;
	}
	if (result != IDOK || RifeSettingsEqual(candidate, settings)) {
		return false;
	}
	CopyRifeSettings(settings, candidate);
	return true;
}
