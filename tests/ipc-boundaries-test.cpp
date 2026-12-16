#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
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
	original.capture_window = true;
	original.output_name = "DP-1";
	original.window = {.uuid = "uuid-1", .app_id = "org.example.Editor", .title = "notes: draft"};
	original.cursor = CursorMode::Hidden;
	original.allow_dmabuf = true;
	original.bgrx_modifiers = {0, 0x1234};
	original.bgra_modifiers = {kDrmModifierInvalid};
	original.rgba_modifiers = {0xfeed};
	original.xrgb210_modifiers = {0x202};
	original.xbgr210_modifiers = {0x303, 0x404};
	if (!check(original.format_capabilities().allow_dmabuf, "window capture retains supported DMA-BUF transport"))
		return false;
	CaptureSettings display_settings = original;
	display_settings.capture_window = false;
	if (!check(display_settings.format_capabilities().allow_dmabuf,
		   "display capture retains supported DMA-BUF transport"))
		return false;

	std::vector<uint8_t> payload;
	std::string error;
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

	return check(selected_configured == 1, "configured output is selected exactly") &&
	       check(selected_default == 2, "default output follows compositor arrangement") &&
	       check(!missing_configured.has_value(), "missing configured output does not fall back") &&
	       check(fallback == 2, "outputs without arrangement data use the left-most display") &&
	       check(!none.has_value(), "empty output list has no selection");
}

} // namespace

int main()
{
	return test_start_payload() && test_output_selection() && test_window_selection() ? 0 : 1;
}
