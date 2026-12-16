#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "engine/ipc/start-payload.hpp"
#include "engine/kwin/output-selection.hpp"

namespace {

bool check(bool condition, const char *description)
{
	if (!condition)
		std::cerr << "IPC/output test failed: " << description << '\n';
	return condition;
}

bool same_settings(const obskwin::CaptureSettings &a, const obskwin::CaptureSettings &b)
{
	return a.output_name == b.output_name && a.cursor == b.cursor && a.allow_dmabuf == b.allow_dmabuf &&
	       a.bgrx_modifiers == b.bgrx_modifiers && a.bgra_modifiers == b.bgra_modifiers &&
	       a.rgba_modifiers == b.rgba_modifiers && a.xrgb210_modifiers == b.xrgb210_modifiers &&
	       a.xbgr210_modifiers == b.xbgr210_modifiers;
}

bool test_start_payload()
{
	using namespace obskwin;
	using namespace obskwin::ipc;
	CaptureSettings original;
	original.output_name = "DP-1";
	original.cursor = CursorMode::Hidden;
	original.allow_dmabuf = true;
	original.bgrx_modifiers = {0, 0x1234};
	original.bgra_modifiers = {kDrmModifierInvalid};
	original.rgba_modifiers = {0xfeed};
	original.xrgb210_modifiers = {0x202};
	original.xbgr210_modifiers = {0x303, 0x404};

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
	request.cursor_embedded = 2;
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "invalid boolean flags are rejected"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	request.output_name_length = static_cast<uint32_t>(kMaxOutputNameBytes + 1);
	std::memcpy(malformed.data(), &request, sizeof(request));
	if (!check(!decode_start_payload(malformed, &error), "oversized output names are rejected"))
		return false;

	malformed = payload;
	std::memcpy(&request, payload.data(), sizeof(request));
	const size_t first_modifier_count = sizeof(request) + request.output_name_length;
	const uint32_t too_many = kMaxModifierCount + 1;
	std::memcpy(malformed.data() + first_modifier_count, &too_many, sizeof(too_many));
	if (!check(!decode_start_payload(malformed, &error), "oversized modifier lists are rejected"))
		return false;

	CaptureSettings invalid = original;
	invalid.bgrx_modifiers.resize(kMaxModifierCount + 1);
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects oversized modifier lists"))
		return false;

	invalid = original;
	invalid.output_name.assign(kMaxOutputNameBytes + 1, 'x');
	if (!check(!encode_start_payload(invalid, malformed, &error), "encoder rejects oversized output names"))
		return false;
	return true;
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
	return test_start_payload() && test_output_selection() ? 0 : 1;
}
