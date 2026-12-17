// SPDX-License-Identifier: GPL-3.0-or-later

#include "driver/clock_offset.h"
#include "driver/pose_list.h"

#include <cmath>
#include <iostream>
#include <numbers>

using namespace wivrn;

static bool check_yaw(bool alternate_sign)
{
	pose_list head(device_id::HEAD);
	const clock_offset offset{.stable = true};
	constexpr float rate = std::numbers::pi_v<float> / 2;
	constexpr XrTime step = 5'000'000;

	for (int i = 0; i < 40; ++i)
	{
		from_headset::tracking tracking{};
		tracking.timestamp = tracking.production_timestamp = 1'000'000'000 + i * step;
		const float angle = rate * (i * step * 1e-9f);
		const float sign = alternate_sign and i % 2 ? -1.f : 1.f;
		auto & pose = tracking.device_poses.emplace_back();
		pose.device = device_id::HEAD;
		pose.flags = from_headset::orientation_valid | from_headset::angular_velocity_valid;
		pose.pose.orientation = {0, sign * std::sin(angle / 2), 0, sign * std::cos(angle / 2)};
		pose.angular_velocity = {0, rate, 0};
		head.update_tracking(tracking, offset);

		if (i < 5)
			continue;

		// Predict 10 ms beyond the newest sample. Check the hemisphere as
		// well as the rotation and recovered angular velocity.
		const auto [time, relation] = head.get_at(tracking.timestamp + 2 * step);
		const auto & q = relation.pose.orientation;
		const auto & v = relation.angular_velocity;
		const float target = (angle + rate * 0.01f) / 2;
		if (!(time == tracking.timestamp and std::abs(q.w - std::cos(target)) < 2e-5f and
		      std::abs(q.y - std::sin(target)) < 2e-5f and std::abs(q.x) < 2e-5f and std::abs(q.z) < 2e-5f and
		      std::abs(v.y - rate) < 0.005f and std::abs(v.x) < 0.005f and std::abs(v.z) < 0.005f))
		{
			std::cerr << "Incorrect yaw prediction at sample " << i << ", alternating signs " << alternate_sign
			          << ", y = " << q.y << ", angular velocity = " << v.y << '\n';
			return false;
		}
	}
	return true;
}

int main()
{
	return check_yaw(false) and check_yaw(true) ? 0 : 1;
}
