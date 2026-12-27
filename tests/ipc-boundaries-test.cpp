#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "engine/ipc/start-payload.hpp"
#include "engine/kwin/output-selection.hpp"
#include "engine/kwin/window-selection.hpp"

namespace {

bool check(bool condition, const char *description)
{
	if (!condition)
		std::cerr << "IPC/output test failed: " << description << '\n';
	return condition;
}

bool same_settings(const obskwin::CaptureSettings &a, const obskwin::CaptureSettings &b)
{
	return a.capture_window == b.capture_window && a.output_name == b.output_name &&
	       a.capture_region == b.capture_region && a.region.x == b.region.x && a.region.y == b.region.y &&
	       a.region.width == b.region.width && a.region.height == b.region.height &&
	       a.window.uuid == b.window.uuid && a.window.app_id == b.window.app_id &&
	       a.window.title == b.window.title && a.cursor == b.cursor && a.allow_dmabuf == b.allow_dmabuf &&
	       a.bgrx_modifiers == b.bgrx_modifiers && a.bgra_modifiers == b.bgra_modifiers &&
	       a.rgba_modifiers == b.rgba_modifiers && a.xrgb210_modifiers == b.xrgb210_modifiers &&
	       a.xbgr210_modifiers == b.xbgr210_modifiers;
}

bool test_start_payload()
{
	using namespace obskwin;
	using namespace obskwin::ipc;
	CaptureSettings original;
	original.capture_region = true;
	original.output_name = "DP-1";
	original.region = {.x = 16, .y = 24, .width = 640, .height = 360};
	original.window = {.uuid = "uuid-1", .app_id = "org.example.Editor", .title = "notes: draft"};
	original.cursor = CursorMode::Hidden;
	original.allow_dmabuf = true;
	original.bgrx_modifiers = {0, 0x1234};
	original.bgra_modifiers = {kDrmModifierInvalid};
	original.rgba_modifiers = {0xfeed};
	original.xrgb210_modifiers = {0x202};
	original.xbgr210_modifiers = {0x303, 0x404};
	if (!check(original.format_capabilities().allow_dmabuf, "capture settings retain supported DMA-BUF transport"))
		return false;
	CaptureSettings display_settings = original;
	if (!check(display_settings.format_capabilities().allow_dmabuf,
		   "display capture retains supported DMA-BUF transport"))
		return false;

	std::vector<uint8_t> payload;
	std::string error;
	CaptureSettings window_settings = original;
	window_settings.capture_region = false;
	window_settings.capture_window = true;
	if (!check(encode_start_payload(window_settings, payload, &error), "window capture without a region encodes"))
		return false;
	const auto decoded_window = decode_start_payload(payload, &error);
	if (!check(decoded_window && same_settings(window_settings, *decoded_window),
		   "window capture remains supported without a screen region"))
		return false;

	if (!check(encode_start_payload(original, payload, &error), "valid capture settings encode") ||
	    !check(payload.size() <= kMaxMessageSize, "encoded payload stays under the message limit"))
		return false;
	auto decoded = decode_start_payload(payload, &error);
	if (!check(decoded.has_value(), "valid encoded settings decode") ||
	    !check(same_settings(original, *decoded), "round-trip preserves capture settings"))
		return false;

	auto malformed = payload;
	malformed.pop_back();
	if (!check(!decode_start_payload(malformed, &error), "truncated modifier data is rejected"))
		return false;

	malformed = payload;
	malformed.push_back(0);
	if (!check(!decode_start_payload(malformed, &error), "trailing bytes are rejected"))
		return false;

	malformed = payload;
	StartPayload request;
	std::memcpy(&request, malformed.data(), sizeof(request));
	request.capture_window = 2;
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "invalid capture target flags are rejected"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	request.capture_region = 2;
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "invalid region flags are rejected"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	request.capture_window = 1;
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "window and region targets cannot be combined"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	request.output_name_length = static_cast<uint32_t>(kMaxTargetStringBytes + 1);
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "oversized output names are rejected"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	const size_t first_modifier_count = sizeof(request) + request.output_name_length + request.window_uuid_length +
					    request.window_app_id_length + request.window_title_length;
	const uint32_t too_many = kMaxModifierCount + 1;
	std::memcpy(malformed.data() + first_modifier_count, &too_many, sizeof(too_many));
	if (!check(!decode_start_payload(malformed, &error), "oversized modifier lists are rejected"))
		return false;

	CaptureSettings invalid = original;
	invalid.bgrx_modifiers.resize(kMaxModifierCount + 1);
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects oversized modifier lists"))
		return false;

	invalid = original;
	invalid.window.title.assign(kMaxTargetStringBytes + 1, 'x');
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects oversized window titles"))
		return false;
	invalid = original;
	invalid.region.width = 0;
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects an empty active region"))
		return false;
	invalid = original;
	invalid.capture_window = true;
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects a region on a window target"))
		return false;
	return true;
}

bool test_window_selection()
{
	using namespace obskwin;
	const std::vector<WindowInfo> windows = {
		{.uuid = "uuid-editor", .app_id = "org.example.Editor", .title = "notes"},
		{.uuid = "uuid-browser", .app_id = "org.example.Browser", .title = "Project"},
	};
	const WindowInfo saved = {.uuid = "closed-uuid", .app_id = "org.example.Editor", .title = "notes"};
	const auto restored = select_window_index(windows, saved);
	if (!check(restored == 0, "closed window resolves to its exact persistent identity"))
		return false;

	const auto reopened = select_window_index(
		{{.uuid = "new-editor-uuid", .app_id = "org.example.Editor", .title = "notes"}}, saved);
	if (!check(reopened == 0, "reopened window resolves to its new compositor UUID"))
		return false;

	const WindowInfo changed_title = {.uuid = "closed-uuid", .app_id = "org.example.Editor", .title = "old title"};
	const auto unique_app = select_window_index(
		{{.uuid = "new-editor-uuid", .app_id = "org.example.Editor", .title = "new title"}}, changed_title);
	if (!check(unique_app == 0, "unique app id restores a window when its title changes"))
		return false;

	const auto ambiguous_app =
		select_window_index({{.uuid = "one", .app_id = "org.example.Editor", .title = "one"},
				     {.uuid = "two", .app_id = "org.example.Editor", .title = "two"}},
				    changed_title);
	if (!check(!ambiguous_app, "ambiguous app-id matches do not redirect to another window"))
		return false;
	const auto duplicate_identity =
		select_window_index({{.uuid = "one", .app_id = "org.example.Editor", .title = "notes"},
				     {.uuid = "two", .app_id = "org.example.Editor", .title = "notes"}},
				    saved);
	if (!check(!duplicate_identity, "duplicate app/title windows require a live UUID match"))
		return false;

	const std::string encoded = encode_window_target(saved);
	const auto decoded = decode_window_target(encoded);
	return check(decoded.has_value(), "window target round-trips through OBS list values") &&
	       check(decoded->uuid == saved.uuid && decoded->app_id == saved.app_id && decoded->title == saved.title,
		     "window target encoding preserves UUID, app id, and title") &&
	       check(!decode_window_target("not-a-window-target"), "malformed window target is rejected");
}

bool test_output_selection()
{
	using namespace obskwin;
	const std::vector<OutputInfo> outputs = {
		{.name = "DP-1", .description = "", .x = 0, .y = 0, .width = 1920, .height = 1080},
		{.name = "HDMI-A-1", .description = "", .x = 1920, .y = 0, .width = 2560, .height = 1440},
		{.name = "eDP-1", .description = "", .x = -1920, .y = 0, .width = 1920, .height = 1200},
	};
	const std::vector<std::string> arrangement = {"eDP-1", "DP-1"};
	const auto selected_configured = select_output_index(outputs, arrangement, "HDMI-A-1");
	const auto selected_default = select_output_index(outputs, arrangement, "");
	const auto missing_configured = select_output_index(outputs, arrangement, "DP-9");
	const auto fallback = select_output_index(outputs, {}, "");
	const auto none = select_output_index({}, arrangement, "");
	const auto priority_one = output_name_for_selector({outputs[2], outputs[0], outputs[1]}, "");
	const auto priority_two =
		output_name_for_selector({outputs[2], outputs[0], outputs[1]}, "priority:2");
	const auto priority_two_unavailable =
		output_name_for_attempt({outputs[2]}, "priority:2");
	const auto priority_two_after_hotplug =
		output_name_for_attempt({outputs[2], outputs[0]}, "priority:2");
	const auto unknown_priority =
		output_name_for_selector({outputs[2], outputs[0], outputs[1]}, "priority:4");
	const auto workspace_region = translate_region_to_workspace(
		outputs[2], CaptureRegion{.x = 25, .y = 40, .width = 320, .height = 200});
	const auto invalid_region =
		translate_region_to_workspace(outputs[2], CaptureRegion{.x = -1, .y = 0, .width = 10, .height = 10});
	const auto screenshot_output = output_name_for_selector({outputs[2], outputs[0], outputs[1]}, "priority:2");

	OutputInfo scaled_rotated{
		.name = "DP-2",
		.description = "",
		.x = -720,
		.y = 0,
		.width = 2560,
		.height = 1440,
		.scale = 2,
		.transform = 1,
	};
	update_logical_output_size(scaled_rotated);
	const auto rotated_region = translate_region_to_workspace(
		scaled_rotated, CaptureRegion{.x = 20, .y = 30, .width = 300, .height = 400});
	OutputInfo dp1 = outputs[0];
	dp1.logical_width = 1920;
	dp1.logical_height = 1080;
	const auto selection = [](CaptureRegion region, int32_t logical_width, int32_t logical_height,
				  bool user_changed = true, bool rescale = false) {
		return RegionSelection{
			.region = region,
			.logical_width = logical_width,
			.logical_height = logical_height,
			.user_changed = user_changed,
			.rescale_on_resolution_change = rescale,
		};
	};
	OutputInfo fractional_scale_output{
		.name = "HDMI-A-1",
		.description = "Fractionally scaled 4K monitor",
		.width = 3840,
		.height = 2160,
		.scale = 2,
	};
	update_logical_output_size(fractional_scale_output);
	apply_logical_output_geometry(fractional_scale_output, 0, 0, 2327, 1309);
	const auto fractional_scale_region = region_for_output_attempt(
		{fractional_scale_output}, "HDMI-A-1",
		std::unordered_map<std::string, RegionSelection>{
			{"HDMI-A-1", selection({.x = 2200, .y = 1200, .width = 100, .height = 100}, 2327, 1309)},
		});
	const auto priority_region = region_for_output_attempt(
		{outputs[2], dp1}, "DP-1",
		std::unordered_map<std::string, RegionSelection>{
			{"eDP-1", selection({.x = 10, .y = 10, .width = 100, .height = 100}, 1920, 1200)},
			{"DP-1", selection({.x = 1800, .y = 900, .width = 400, .height = 300}, 1920, 1080)},
		});
	const auto clipped_rotated_region = region_for_output_attempt(
		{scaled_rotated}, "DP-2",
		std::unordered_map<std::string, RegionSelection>{
			{"DP-2", selection({.x = 600, .y = 1000, .width = 300, .height = 500}, 1920, 1080)},
		});
	const auto expanded_output_region = region_for_output_attempt(
		{dp1}, "DP-1",
		std::unordered_map<std::string, RegionSelection>{
			{"DP-1", selection({.x = 100, .y = 100, .width = 1500, .height = 800}, 1920, 1080)},
		});
	const auto remaining_region = region_for_output_attempt(
		{dp1}, "DP-1",
		std::unordered_map<std::string, RegionSelection>{
			{"DP-1", selection({.x = 100, .y = 100, .width = 0, .height = 0}, 1920, 1080)},
		});
	const auto full_monitor_region = region_for_output_attempt(
		{dp1}, "DP-1",
		std::unordered_map<std::string, RegionSelection>{
			{"DP-1", selection({.x = 100, .y = 100, .width = 10, .height = 10}, 1280, 720, false)},
		});
	RegionSelection preserved_selection = selection({.x = 1500, .y = 900, .width = 600, .height = 400}, 1920, 1080);
	const auto clipped_preserved_region = region_for_output_attempt(
		{OutputInfo{
			.name = "DP-4",
			.description = "",
			.width = 1280,
			.height = 720,
			.logical_width = 1280,
			.logical_height = 720,
		}},
		"DP-4", std::unordered_map<std::string, RegionSelection>{{"DP-4", preserved_selection}});
	RegionSelection rescalable =
		selection({.x = 100, .y = 100, .width = 900, .height = 500}, 1920, 1080, true, true);
	rescalable.precise_x = static_cast<uint64_t>(rescalable.region.x) * kRegionCoordinatePrecision;
	rescalable.precise_y = static_cast<uint64_t>(rescalable.region.y) * kRegionCoordinatePrecision;
	rescalable.precise_width = static_cast<uint64_t>(rescalable.region.width) * kRegionCoordinatePrecision;
	rescalable.precise_height = static_cast<uint64_t>(rescalable.region.height) * kRegionCoordinatePrecision;
	const RegionSelection scaled_selection = region_selection_at_resolution(rescalable, 3440, 1440);
	const RegionSelection restored_selection = region_selection_at_resolution(scaled_selection, 1920, 1080);
	const auto rescaled_region = region_for_output_attempt(
		{OutputInfo{
			.name = "DP-3",
			.description = "",
			.width = 3440,
			.height = 1440,
			.logical_width = 3440,
			.logical_height = 1440,
		}},
		"DP-3", std::unordered_map<std::string, RegionSelection>{{"DP-3", rescalable}});
	RegionSelection websocket_full = selection({.x = 0, .y = 0, .width = 1920, .height = 1080},
						   1920, 1080, false, true);
	websocket_full.precise_width = 1920ULL * kRegionCoordinatePrecision;
	websocket_full.precise_height = 1080ULL * kRegionCoordinatePrecision;
	websocket_full.region = {.x = 120, .y = 30, .width = 800, .height = 400};
	const bool normalized_websocket_full = normalize_region_selection_settings(websocket_full, 1920, 1080);
	const RegionSelection scaled_websocket_selection =
		region_selection_at_resolution(websocket_full, 3840, 2160);
	RegionSelection websocket_fractional =
		selection({.x = 100, .y = 50, .width = 400, .height = 300}, 1920, 1080, true, true);
	websocket_fractional.precise_x = 100ULL * kRegionCoordinatePrecision + 40000;
	websocket_fractional.precise_y = 50ULL * kRegionCoordinatePrecision + 30000;
	websocket_fractional.precise_width = 400ULL * kRegionCoordinatePrecision + 40000;
	websocket_fractional.precise_height = 300ULL * kRegionCoordinatePrecision + 30000;
	const bool unchanged_fractional_selection =
		!normalize_region_selection_settings(websocket_fractional, 1920, 1080);
	websocket_fractional.region.x = 250;
	const bool normalized_websocket_edit = normalize_region_selection_settings(websocket_fractional, 1920, 1080);
	RegionSelection tiny_rescalable = selection({.x = 0, .y = 0, .width = 2, .height = 2}, 7680, 4320, true, true);
	tiny_rescalable.precise_width = 2 * kRegionCoordinatePrecision;
	tiny_rescalable.precise_height = 2 * kRegionCoordinatePrecision;
	const auto tiny_rescaled_region = region_for_output_attempt(
		{OutputInfo{
			.name = "DP-4",
			.description = "",
			.width = 1080,
			.height = 607,
			.logical_width = 1080,
			.logical_height = 607,
		}},
		"DP-4", std::unordered_map<std::string, RegionSelection>{{"DP-4", tiny_rescalable}});

	return check(selected_configured == 1, "configured output is selected exactly") &&
	       check(selected_default == 2, "default output follows compositor arrangement") &&
	       check(!missing_configured.has_value(), "missing configured output does not fall back") &&
	       check(fallback == 2, "outputs without arrangement data use the left-most display") &&
	       check(!none.has_value(), "empty output list has no selection") &&
	       check(priority_one == "eDP-1", "Priority 1 follows KDE's ordered output list") &&
	       check(priority_two == "DP-1", "Priority N follows KDE's ordered output list") &&
	       check(priority_two_unavailable == "priority:2",
		     "an unavailable Priority N remains unresolved and fails closed for this attempt") &&
	       check(priority_two_after_hotplug == "DP-1",
		     "a fresh attempt resolves Priority N after the output appears") &&
	       check(screenshot_output == std::optional<std::string>("DP-1"),
		     "ScreenShot2 target resolves a Priority N selector to the physical output name") &&
	       check(!unknown_priority, "an unavailable priority alias does not select another display") &&
	       check(workspace_region && workspace_region->x == -1895 && workspace_region->y == 40 &&
			     workspace_region->width == 320 && workspace_region->height == 200,
		     "output-relative regions translate to logical workspace coordinates") &&
	       check(scaled_rotated.logical_width == 720 && scaled_rotated.logical_height == 1280,
		     "rotated output dimensions account for both transform and integer scale") &&
	       check(rotated_region && rotated_region->x == -700 && rotated_region->y == 30 &&
			     rotated_region->width == 300 && rotated_region->height == 400,
		     "scaled and rotated output regions remain logical and output-relative") &&
	       check(priority_region && priority_region->x == 1800 && priority_region->y == 900 &&
			     priority_region->width == 120 && priority_region->height == 180,
		     "Priority N retry binds the crop saved for the newly resolved physical output") &&
	       check(clipped_rotated_region && clipped_rotated_region->x == 600 && clipped_rotated_region->y == 1000 &&
			     clipped_rotated_region->width == 120 && clipped_rotated_region->height == 280,
		     "a saved crop is clipped to the resolved output's current logical bounds") &&
	       check(fractional_scale_output.logical_width == 2327 && fractional_scale_output.logical_height == 1309 &&
			     fractional_scale_region && fractional_scale_region->x == 2200 &&
			     fractional_scale_region->y == 1200 && fractional_scale_region->width == 100 &&
			     fractional_scale_region->height == 100,
		     "fractional-scale logical output geometry prevents valid lower-right regions from being clipped") &&
	       check(expanded_output_region && expanded_output_region->width == 1500 &&
			     expanded_output_region->height == 800,
		     "a crop is not prematurely clipped to stale output dimensions") &&
	       check(remaining_region && remaining_region->x == 100 && remaining_region->y == 100 &&
			     remaining_region->width == 1820 && remaining_region->height == 980,
		     "zero crop dimensions expand from the selected origin") &&
	       check(full_monitor_region && full_monitor_region->x == 0 && full_monitor_region->y == 0 &&
			     full_monitor_region->width == 1920 && full_monitor_region->height == 1080,
		     "the untouched full-monitor state follows current output bounds") &&
	       check(clipped_preserved_region && clipped_preserved_region->x == 1279 &&
			     clipped_preserved_region->y == 719 && clipped_preserved_region->width == 1 &&
			     clipped_preserved_region->height == 1 && preserved_selection.region.x == 1500 &&
			     preserved_selection.region.y == 900 && preserved_selection.region.width == 600 &&
			     preserved_selection.region.height == 400,
		     "an unscaled selection is clipped for capture without changing its saved pixels") &&
	       check(scaled_selection.region.x == 179 && scaled_selection.region.y == 133 &&
			     scaled_selection.region.width == 1613 && scaled_selection.region.height == 667 &&
			     scaled_selection.precise_x !=
				     static_cast<uint64_t>(scaled_selection.region.x) * kRegionCoordinatePrecision &&
			     rescaled_region && rescaled_region->x == scaled_selection.region.x &&
			     rescaled_region->y == scaled_selection.region.y &&
			     rescaled_region->width == scaled_selection.region.width &&
			     rescaled_region->height == scaled_selection.region.height,
		     "rescaling updates and rounds the visible selection at the new resolution") &&
	       check(restored_selection.region.x == 100 && restored_selection.region.y == 100 &&
			     restored_selection.region.width == 900 && restored_selection.region.height == 500 &&
			     restored_selection.precise_x == rescalable.precise_x &&
			     restored_selection.precise_y == rescalable.precise_y &&
			     restored_selection.precise_width == rescalable.precise_width &&
			     restored_selection.precise_height == rescalable.precise_height,
		     "fractional pixels restore the original selection after a resolution round trip") &&
	       check(tiny_rescaled_region && tiny_rescaled_region->width == 1 && tiny_rescaled_region->height == 1,
		     "positive rescaled crop extents that round below one pixel remain a one-pixel crop") &&
	       check(normalized_websocket_full && websocket_full.user_changed &&
			     websocket_full.precise_x == 120ULL * kRegionCoordinatePrecision &&
			     websocket_full.precise_y == 30ULL * kRegionCoordinatePrecision &&
			     websocket_full.logical_width == 1920 && websocket_full.logical_height == 1080 &&
			     scaled_websocket_selection.region.x == 240 &&
			     scaled_websocket_selection.region.y == 60 &&
			     scaled_websocket_selection.region.width == 1600 &&
			     scaled_websocket_selection.region.height == 800,
		     "OBS WebSocket integer edits become a manual selection and rescale from the edited coordinates") &&
	       check(unchanged_fractional_selection && normalized_websocket_edit &&
			     websocket_fractional.precise_x == 250ULL * kRegionCoordinatePrecision &&
			     websocket_fractional.precise_y == 50ULL * kRegionCoordinatePrecision + 30000 &&
			     websocket_fractional.precise_width == 400ULL * kRegionCoordinatePrecision + 40000 &&
			     websocket_fractional.precise_height == 300ULL * kRegionCoordinatePrecision + 30000,
		     "OBS WebSocket edits replace only stale precision while preserving unchanged fractional fields") &&
	       check(region_stream_scale(4, scaled_rotated.scale) == 2.0 &&
			     region_stream_scale(5, scaled_rotated.scale) == 0.0,
		     "region streams pass scale before v5 and defer to KWin from v5") &&
	       check(!invalid_region, "negative output-relative region coordinates are rejected");
}

} // namespace

int main()
{
	return test_start_payload() && test_output_selection() && test_window_selection() ? 0 : 1;
}
