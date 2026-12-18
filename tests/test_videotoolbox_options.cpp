// SPDX-License-Identifier: GPL-3.0-or-later

#include "encoder/encoder_settings.h"

#include <iostream>

using namespace wivrn;
using vt = videotoolbox_options;

int main()
{
	bool ok = true;
	auto check = [&](const std::map<std::string, std::string> & options, video_codec codec, bool alpha,
	                 vt::mode at_90, vt::mode at_120, std::string invalid = "") {
		std::string warning;
		auto result = vt::parse(options, codec, alpha, [&](const std::string & message) { warning += message; });
		if (result.effective(90) != at_90 or result.effective(99.9f) != at_90 or
		    result.effective(100) != at_120 or result.effective(120) != at_120 or
		    (invalid.empty() ? !warning.empty() : warning.find(invalid) == std::string::npos))
		{
			std::cerr << "Unexpected VideoToolbox selection for " << (alpha ? "alpha" : "RGB")
			          << ", codec " << codec << ", mode " << (options.contains("mode") ? options.at("mode") : "default")
			          << ", warning: " << warning << '\n';
			ok = false;
		}
	};

	check({}, h265, false, vt::quality, vt::speed);
	check({}, h265, true, vt::low_latency, vt::low_latency);
	check({{"mode", "auto"}}, h265, false, vt::quality, vt::speed);
	check({{"mode", "auto"}}, h265, true, vt::low_latency, vt::low_latency);
	check({}, h264, false, vt::low_latency, vt::low_latency);
	check({{"mode", "low_latency"}}, h265, false, vt::low_latency, vt::low_latency);
	check({{"mode", "quality"}}, h265, false, vt::quality, vt::quality);
	check({{"mode", "speed"}}, h265, true, vt::speed, vt::speed);
	check({{"mode", "fast"}}, h265, false, vt::quality, vt::speed, "fast");
	check({{"mode", "speed"}}, h264, false, vt::low_latency, vt::low_latency, "speed");
	check({{"mode", "speed"}, {"typo", "1"}}, h265, false, vt::speed, vt::speed, "typo");
	return ok ? 0 : 1;
}
