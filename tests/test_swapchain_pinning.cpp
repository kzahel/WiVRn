// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor/swapchain_pin.h"

#include "multi/comp_multi_private.h"
#include "os/os_threading.h"
#include "util/comp_swapchain.h"
#include "util/u_handles.h"
#include "util/u_pacing.h"
#include "util/u_time.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#if defined(WIVRN_TEST_IPC_SERVER)
#include "xrt/xrt_instance.h"

extern "C" int listen_socket = -1;

extern "C" xrt_result_t
xrt_instance_create(struct xrt_instance_info * ii, struct xrt_instance ** out_xinst)
{
	(void)ii;
	(void)out_xinst;
	return XRT_ERROR_NOT_IMPLEMENTED;
}
#endif

#if defined(WIVRN_TEST_IPC_SERVER) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
#include "ipc_server_generated.h"
#include "server/ipc_server.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace wivrn;

#define CHECK(cond)                                                                                \
	do                                                                                             \
	{                                                                                              \
		if (!(cond))                                                                               \
		{                                                                                          \
			std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " #cond << '\n';          \
			return false;                                                                          \
		}                                                                                          \
	} while (0)

namespace
{

struct test_comp_swapchain
{
	vk_bundle vk{};
	struct comp_swapchain sc{};
	bool errorcheck_mutex = false;

	explicit test_comp_swapchain(uint32_t image_count, bool use_errorcheck_mutex) :
	        errorcheck_mutex(use_errorcheck_mutex)
	{
		vk.log_level = U_LOGGING_WARN;

		// Use the standard comp_swapchain_import_init entry point with an
		// out-of-range native_image_count so set_common_fields wires up the
		// real static swapchain_{inc,dec}_image_use and swapchain_wait_image
		// hooks without requiring any Vulkan device or custom header exports.
		xrt_swapchain_create_info info{};
		xrt_result_t init_res = comp_swapchain_import_init(
		        &sc, nullptr, &vk, nullptr, &info, nullptr, XRT_MAX_SWAPCHAIN_IMAGES + 1);
		assert(init_res != XRT_SUCCESS);
		(void)init_res;

		sc.base.base.reference.count = 1;
		sc.base.base.image_count = image_count;
		sc.base.base.destroy = [](xrt_swapchain *) {};
		assert(sc.base.base.acquire_image != nullptr);
		assert(sc.base.base.release_image != nullptr);
		assert(sc.base.base.inc_image_use != nullptr);
		assert(sc.base.base.dec_image_use != nullptr);
		assert(sc.base.base.wait_image != nullptr);

		for (uint32_t i = 0; i < image_count; ++i)
		{
			int push_ret = u_index_fifo_push(&sc.fifo, i);
			assert(push_ret == 0);
			int ret = pthread_cond_init(&sc.images[i].use_cond, nullptr);
			assert(ret == 0);
			if (use_errorcheck_mutex)
			{
				pthread_mutexattr_t attr;
				ret = pthread_mutexattr_init(&attr);
				assert(ret == 0);
				ret = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
				assert(ret == 0);
				ret = pthread_mutex_init(&sc.images[i].use_mutex.mutex, &attr);
				assert(ret == 0);
				pthread_mutexattr_destroy(&attr);
#ifndef NDEBUG
				sc.images[i].use_mutex.initialized = true;
				sc.images[i].use_mutex.recursive = false;
#endif
			}
			else
			{
				ret = os_mutex_init(&sc.images[i].use_mutex);
				assert(ret == 0);
			}
			sc.images[i].use_count = 0;
		}
	}

	~test_comp_swapchain()
	{
		for (uint32_t i = 0; i < sc.base.base.image_count; ++i)
		{
			assert(sc.images[i].use_count == 0);
			os_mutex_destroy(&sc.images[i].use_mutex);
			pthread_cond_destroy(&sc.images[i].use_cond);
		}
	}

	xrt_swapchain * base()
	{
		return &sc.base.base;
	}
};

struct mock_swapchain
{
	xrt_swapchain base{};
	std::vector<std::atomic<uint32_t>> use_counts;
	std::atomic<uint32_t> total_incs{0};
	std::atomic<uint32_t> total_decs{0};
	std::atomic<uint32_t> destroy_calls{0};
	std::atomic<bool> destroyed_with_nonzero_use{false};

	explicit mock_swapchain(uint32_t image_count, bool with_use_hooks = true) :
	        use_counts(image_count)
	{
		for (auto & c: use_counts)
			c.store(0);
		base.reference.count = 1;
		base.image_count = image_count;
		if (with_use_hooks)
		{
			base.inc_image_use = &mock_swapchain::inc_use;
			base.dec_image_use = &mock_swapchain::dec_use;
		}
		base.destroy = &mock_swapchain::destroy;
	}

	static xrt_result_t inc_use(xrt_swapchain * xsc, uint32_t index)
	{
		auto * self = reinterpret_cast<mock_swapchain *>(xsc);
		if (index >= self->use_counts.size())
			return XRT_ERROR_INVALID_ARGUMENT;
		self->use_counts[index].fetch_add(1, std::memory_order_relaxed);
		self->total_incs.fetch_add(1, std::memory_order_relaxed);
		return XRT_SUCCESS;
	}

	static xrt_result_t dec_use(xrt_swapchain * xsc, uint32_t index)
	{
		auto * self = reinterpret_cast<mock_swapchain *>(xsc);
		if (index >= self->use_counts.size())
			return XRT_ERROR_INVALID_ARGUMENT;
		uint32_t prev = self->use_counts[index].fetch_sub(1, std::memory_order_relaxed);
		assert(prev > 0);
		self->total_decs.fetch_add(1, std::memory_order_relaxed);
		return XRT_SUCCESS;
	}

	static void destroy(xrt_swapchain * xsc)
	{
		auto * self = reinterpret_cast<mock_swapchain *>(xsc);
		for (const auto & c: self->use_counts)
		{
			if (c.load(std::memory_order_relaxed) != 0)
				self->destroyed_with_nonzero_use.store(true, std::memory_order_relaxed);
		}
		self->destroy_calls.fetch_add(1, std::memory_order_relaxed);
	}
};

struct dummy_pacing_app
{
	u_pacing_app base{};

	dummy_pacing_app()
	{
		base.predict = [](u_pacing_app *, int64_t, int64_t * fid, int64_t * wake, int64_t * disp, int64_t * period) {
			*fid = 1;
			*wake = 0;
			*disp = 0;
			*period = 11'111'111;
		};
		base.mark_point = [](u_pacing_app *, int64_t, u_timing_point, int64_t) {};
		base.mark_delivered = [](u_pacing_app *, int64_t, int64_t, int64_t) {};
		base.mark_gpu_done = [](u_pacing_app *, int64_t, int64_t) {};
		base.mark_discarded = [](u_pacing_app *, int64_t, int64_t) {};
		base.latched = [](u_pacing_app *, int64_t, int64_t, int64_t) {};
		base.retired = [](u_pacing_app *, int64_t, int64_t) {};
		base.info = [](u_pacing_app *, int64_t, int64_t, int64_t) {};
		base.destroy = [](u_pacing_app *) {};
	}
};

struct dummy_pacing_factory
{
	u_pacing_app_factory base{};
	dummy_pacing_app app{};

	dummy_pacing_factory()
	{
		base.create = [](u_pacing_app_factory * upaf, u_pacing_app ** out_upa) -> xrt_result_t {
			auto * self = reinterpret_cast<dummy_pacing_factory *>(upaf);
			*out_upa = &self->app.base;
			return XRT_SUCCESS;
		};
		base.destroy = [](u_pacing_app_factory *) {};
	}
};

struct test_multi_env
{
	xrt_compositor_native xcn{};
	dummy_pacing_factory upaf{};
	struct multi_system_compositor msc{};

	test_multi_env()
	{
		msc.xcn = &xcn;
		msc.upaf = &upaf.base;
		os_mutex_init(&msc.list_and_timing_lock);
		os_mutex_init(&msc.wake_mutex);
		os_cond_init(&msc.wake_cond);
		os_thread_helper_init(&msc.oth);
	}

	~test_multi_env()
	{
		os_thread_helper_destroy(&msc.oth);
		os_cond_destroy(&msc.wake_cond);
		os_mutex_destroy(&msc.wake_mutex);
		os_mutex_destroy(&msc.list_and_timing_lock);
	}
};

bool test_comp_swapchain_bounds_and_timeouts()
{
	test_comp_swapchain tsc(3, true);
	xrt_swapchain * xsc = tsc.base();

	// Out-of-range index returns XRT_ERROR_INVALID_ARGUMENT.
	CHECK(xrt_swapchain_inc_image_use(xsc, 3) == XRT_ERROR_INVALID_ARGUMENT);
	CHECK(xrt_swapchain_dec_image_use(xsc, 3) == XRT_ERROR_INVALID_ARGUMENT);
	CHECK(xrt_swapchain_wait_image(xsc, 0, 3) == XRT_ERROR_INVALID_ARGUMENT);

	// Unpinned image returns immediately on wait (0, finite, and infinite).
	CHECK(xrt_swapchain_wait_image(xsc, 0, 0) == XRT_SUCCESS);
	CHECK(xrt_swapchain_wait_image(xsc, 10 * U_TIME_1MS_IN_NS, 0) == XRT_SUCCESS);
	CHECK(xrt_swapchain_wait_image(xsc, XRT_INFINITE_DURATION, 0) == XRT_SUCCESS);

	// Pin image 0 and verify non-positive and finite timeouts return XRT_TIMEOUT.
	CHECK(xrt_swapchain_inc_image_use(xsc, 0) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count == 1);
	CHECK(xrt_swapchain_wait_image(xsc, 0, 0) == XRT_TIMEOUT);
	CHECK(xrt_swapchain_wait_image(xsc, -100, 0) == XRT_TIMEOUT);

	const auto t0 = std::chrono::steady_clock::now();
	CHECK(xrt_swapchain_wait_image(xsc, 20 * U_TIME_1MS_IN_NS, 0) == XRT_TIMEOUT);
	const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                                std::chrono::steady_clock::now() - t0)
	                                .count();
	CHECK(elapsed_ms >= 10);

	// Unpin image 0 -> mutex must be cleanly unlocked (no double-unlock).
	CHECK(xrt_swapchain_dec_image_use(xsc, 0) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count == 0);
	CHECK(pthread_mutex_trylock(&tsc.sc.images[0].use_mutex.mutex) == 0);
	CHECK(pthread_mutex_unlock(&tsc.sc.images[0].use_mutex.mutex) == 0);
	CHECK(xrt_swapchain_wait_image(xsc, 0, 0) == XRT_SUCCESS);
	return true;
}

bool test_comp_swapchain_blocking_and_overlapping_wakeup()
{
	test_comp_swapchain tsc(3, true);
	xrt_swapchain * xsc = tsc.base();

	// Two overlapping pins on image 1 (e.g. repeated layer across 2 slots).
	CHECK(xrt_swapchain_inc_image_use(xsc, 1) == XRT_SUCCESS);
	CHECK(xrt_swapchain_inc_image_use(xsc, 1) == XRT_SUCCESS);

	std::atomic<bool> waiter_started{false};
	std::atomic<bool> waiter_done{false};
	std::atomic<xrt_result_t> wait_result{XRT_ERROR_VULKAN};

	std::thread waiter([&] {
		waiter_started.store(true, std::memory_order_release);
		wait_result.store(xrt_swapchain_wait_image(xsc, XRT_INFINITE_DURATION, 1), std::memory_order_release);
		waiter_done.store(true, std::memory_order_release);
	});

	while (!waiter_started.load(std::memory_order_acquire))
		std::this_thread::yield();
	std::this_thread::sleep_for(std::chrono::milliseconds(15));
	CHECK(!waiter_done.load(std::memory_order_acquire));

	// First dec brings use_count 2 -> 1; waiter must remain blocked.
	CHECK(xrt_swapchain_dec_image_use(xsc, 1) == XRT_SUCCESS);
	std::this_thread::sleep_for(std::chrono::milliseconds(15));
	CHECK(!waiter_done.load(std::memory_order_acquire));

	// Second dec brings use_count 1 -> 0; waiter must wake immediately.
	CHECK(xrt_swapchain_dec_image_use(xsc, 1) == XRT_SUCCESS);
	waiter.join();

	CHECK(waiter_done.load(std::memory_order_acquire));
	CHECK(wait_result.load(std::memory_order_acquire) == XRT_SUCCESS);
	CHECK(tsc.sc.images[1].use_count == 0);
	return true;
}

bool test_comp_swapchain_no_double_unlock_under_contention(bool use_errorcheck)
{
	test_comp_swapchain tsc(1, use_errorcheck);
	xrt_swapchain * xsc = tsc.base();

	std::atomic<bool> stop{false};
	std::atomic<bool> lock_violation{false};
	std::atomic<bool> in_cs{false};

	auto contender_fn = [&] {
		while (!stop.load(std::memory_order_acquire))
		{
			if (pthread_mutex_lock(&tsc.sc.images[0].use_mutex.mutex) != 0)
			{
				lock_violation.store(true, std::memory_order_release);
				break;
			}
			if (in_cs.exchange(true, std::memory_order_acq_rel))
				lock_violation.store(true, std::memory_order_release);
			std::this_thread::yield();
			in_cs.store(false, std::memory_order_release);
			if (pthread_mutex_unlock(&tsc.sc.images[0].use_mutex.mutex) != 0)
			{
				lock_violation.store(true, std::memory_order_release);
				break;
			}
		}
	};

	std::thread contender1(contender_fn);
	std::thread contender2(contender_fn);

	std::thread waiter([&] {
		while (!stop.load(std::memory_order_acquire))
		{
			xrt_result_t r = xrt_swapchain_wait_image(xsc, 50 * U_TIME_1MS_IN_NS, 0);
			if (r != XRT_SUCCESS && r != XRT_TIMEOUT)
				lock_violation.store(true, std::memory_order_release);
		}
	});

	for (int iter = 0; iter < 2000; ++iter)
	{
		CHECK(xrt_swapchain_inc_image_use(xsc, 0) == XRT_SUCCESS);
		CHECK(xrt_swapchain_dec_image_use(xsc, 0) == XRT_SUCCESS);
	}

	stop.store(true, std::memory_order_release);
	contender1.join();
	contender2.join();
	waiter.join();

	CHECK(!lock_violation.load(std::memory_order_acquire));
	CHECK(tsc.sc.images[0].use_count == 0);
	return true;
}

bool test_pin_set_normal_and_dedup_layers()
{
	mock_swapchain color_sc(3);
	mock_swapchain depth_sc(3);
	mock_swapchain quad_sc(2);
	mock_swapchain cyl_sc(2);
	mock_swapchain eq2_sc(2);

	comp_layer_accum accum{};
	xrt_layer_frame_data frame_data{};
	comp_layer_accum_begin(&accum, &frame_data);

	xrt_swapchain * color_views[XRT_MAX_VIEWS] = {&color_sc.base, &color_sc.base};
	xrt_swapchain * depth_views[XRT_MAX_VIEWS] = {&depth_sc.base, &depth_sc.base};
	xrt_layer_data proj{};
	proj.type = XRT_LAYER_PROJECTION_DEPTH;
	proj.view_count = 2;
	proj.depth.v[0].sub.image_index = 1;
	proj.depth.v[1].sub.image_index = 1; // duplicate in same slot -> deduped
	proj.depth.d[0].sub.image_index = 0;
	proj.depth.d[1].sub.image_index = 2;
	comp_layer_accum_projection_depth(&accum, color_views, depth_views, &proj);

	xrt_layer_data quad{};
	quad.type = XRT_LAYER_QUAD;
	quad.quad.sub.image_index = 1;
	comp_layer_accum_quad(&accum, &quad_sc.base, &quad);

	xrt_layer_data cyl{};
	cyl.type = XRT_LAYER_CYLINDER;
	cyl.cylinder.sub.image_index = 0;
	comp_layer_accum_cylinder(&accum, &cyl_sc.base, &cyl);

	xrt_layer_data eq2{};
	eq2.type = XRT_LAYER_EQUIRECT2;
	eq2.equirect2.sub.image_index = 1;
	comp_layer_accum_equirect2(&accum, &eq2_sc.base, &eq2);

	accum.layers[accum.layer_count].data.type = XRT_LAYER_PASSTHROUGH;
	accum.layer_count++;

	swapchain_pin_set slot;
	CHECK(slot.pin_layers(accum));

	CHECK(slot.has_pins());
	CHECK(slot.count() == 6);
	CHECK(color_sc.use_counts[1].load() == 1);
	CHECK(color_sc.base.reference.count == 2);
	CHECK(depth_sc.use_counts[0].load() == 1);
	CHECK(depth_sc.use_counts[2].load() == 1);
	CHECK(depth_sc.base.reference.count == 3);
	CHECK(quad_sc.use_counts[1].load() == 1);
	CHECK(cyl_sc.use_counts[0].load() == 1);
	CHECK(eq2_sc.use_counts[1].load() == 1);

	std::thread t1([&] { slot.unpin(); });
	std::thread t2([&] { slot.unpin(); });
	slot.unpin();
	t1.join();
	t2.join();

	CHECK(!slot.has_pins());
	CHECK(color_sc.use_counts[1].load() == 0);
	CHECK(color_sc.total_incs.load() == 1);
	CHECK(color_sc.total_decs.load() == 1);
	CHECK(color_sc.base.reference.count == 1);
	CHECK(depth_sc.use_counts[0].load() == 0);
	CHECK(depth_sc.use_counts[2].load() == 0);
	CHECK(depth_sc.total_incs.load() == 2);
	CHECK(depth_sc.total_decs.load() == 2);
	CHECK(depth_sc.base.reference.count == 1);
	CHECK(quad_sc.use_counts[1].load() == 0);
	CHECK(quad_sc.base.reference.count == 1);
	CHECK(cyl_sc.use_counts[0].load() == 0);
	CHECK(cyl_sc.base.reference.count == 1);
	CHECK(eq2_sc.use_counts[1].load() == 0);
	CHECK(eq2_sc.base.reference.count == 1);
	return true;
}

// Verifies swapchain_acquire_image skips pinned images at the FIFO head while
// preserving FIFO order among free images, and falls back to the original head
// when every queued image is currently pinned.
bool test_fifo_acquire_skips_pinned_and_preserves_order()
{
	test_comp_swapchain tsc(3, true);
	xrt_swapchain * xsc = tsc.base();

	uint32_t idx = UINT32_MAX;
	// Cycle 0 -> FIFO [1, 2, 0], pin 0.
	CHECK(xrt_swapchain_acquire_image(xsc, &idx) == XRT_SUCCESS && idx == 0);
	CHECK(xrt_swapchain_wait_image(xsc, 0, idx) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, idx) == XRT_SUCCESS);
	CHECK(xrt_swapchain_inc_image_use(xsc, 0) == XRT_SUCCESS);

	// Cycle 1 and 2 -> FIFO [0, 1, 2] with pinned image 0 at the FIFO head.
	CHECK(xrt_swapchain_acquire_image(xsc, &idx) == XRT_SUCCESS && idx == 1);
	CHECK(xrt_swapchain_wait_image(xsc, 0, idx) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, idx) == XRT_SUCCESS);

	CHECK(xrt_swapchain_acquire_image(xsc, &idx) == XRT_SUCCESS && idx == 2);
	CHECK(xrt_swapchain_wait_image(xsc, 0, idx) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, idx) == XRT_SUCCESS);

	// Next acquire MUST skip pinned image 0 and return free image 1, then free image 2.
	uint32_t first_free = UINT32_MAX;
	uint32_t second_free = UINT32_MAX;
	CHECK(xrt_swapchain_acquire_image(xsc, &first_free) == XRT_SUCCESS && first_free == 1);
	CHECK(xrt_swapchain_wait_image(xsc, 0, first_free) == XRT_SUCCESS);
	CHECK(xrt_swapchain_acquire_image(xsc, &second_free) == XRT_SUCCESS && second_free == 2);
	CHECK(xrt_swapchain_wait_image(xsc, 0, second_free) == XRT_SUCCESS);

	CHECK(xrt_swapchain_release_image(xsc, first_free) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, second_free) == XRT_SUCCESS);
	// FIFO is now [0, 1, 2]. Pin 1 and 2 as well -> all busy -> must fall back to original head 0.
	CHECK(xrt_swapchain_inc_image_use(xsc, 1) == XRT_SUCCESS);
	CHECK(xrt_swapchain_inc_image_use(xsc, 2) == XRT_SUCCESS);

	uint32_t all_busy_0 = UINT32_MAX;
	uint32_t all_busy_1 = UINT32_MAX;
	uint32_t all_busy_2 = UINT32_MAX;
	CHECK(xrt_swapchain_acquire_image(xsc, &all_busy_0) == XRT_SUCCESS && all_busy_0 == 0);
	CHECK(xrt_swapchain_acquire_image(xsc, &all_busy_1) == XRT_SUCCESS && all_busy_1 == 1);
	CHECK(xrt_swapchain_acquire_image(xsc, &all_busy_2) == XRT_SUCCESS && all_busy_2 == 2);
	CHECK(xrt_swapchain_acquire_image(xsc, &idx) == XRT_ERROR_NO_IMAGE_AVAILABLE);

	CHECK(xrt_swapchain_release_image(xsc, all_busy_0) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, all_busy_1) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, all_busy_2) == XRT_SUCCESS);
	CHECK(xrt_swapchain_dec_image_use(xsc, 0) == XRT_SUCCESS);
	CHECK(xrt_swapchain_dec_image_use(xsc, 1) == XRT_SUCCESS);
	CHECK(xrt_swapchain_dec_image_use(xsc, 2) == XRT_SUCCESS);
	return true;
}

// Regression test for P1.1, FIFO forward progress, and progress->scheduled->delivered pinning:
// exercises real acquire_image/wait_image/release_image cycling end-to-end and proves an image
// stays protected from initial acceptance in progress through scheduled, delivered, and repeated
// compositor presentation, while FIFO acquire skips pinned images so forward progress never stalls.
bool test_multi_delivered_protects_gap_before_repeated_layer()
{
	test_multi_env env;
	xrt_session_info xsi{};
	xrt_compositor_native * mc_xcn = nullptr;
	CHECK(multi_compositor_create(&env.msc, &xsi, nullptr, &mc_xcn) == XRT_SUCCESS);
	xrt_compositor * mc_xc = &mc_xcn->base;
	struct multi_compositor * mc = multi_compositor(mc_xc);

	xrt_begin_session_info bsi{};
	bsi.view_type = XRT_VIEW_TYPE_STEREO;
	CHECK(xrt_comp_begin_session(mc_xc, &bsi) == XRT_SUCCESS);

	test_comp_swapchain tsc(3, true);
	xrt_swapchain * xsc = tsc.base();
	xrt_device dummy_dev{};

	// Client acquires image 0 via real FIFO acquire/wait/release.
	uint32_t img_a = UINT32_MAX;
	CHECK(xrt_swapchain_acquire_image(xsc, &img_a) == XRT_SUCCESS && img_a == 0);
	CHECK(xrt_swapchain_wait_image(xsc, 0, img_a) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, img_a) == XRT_SUCCESS);

	// Submit Frame A referencing image 0 into multi_compositor.
	xrt_layer_frame_data frame_a{};
	frame_a.frame_id = 1;
	frame_a.display_time_ns = 1'000'000'000;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_a) == XRT_SUCCESS);
	xrt_swapchain * views[XRT_MAX_VIEWS] = {xsc, xsc};
	xrt_layer_data proj_a{};
	proj_a.type = XRT_LAYER_PROJECTION;
	proj_a.view_count = 2;
	proj_a.proj.v[0].sub.image_index = img_a;
	proj_a.proj.v[1].sub.image_index = img_a;
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_a) == XRT_SUCCESS);

	// First-delivery race check: image 0 must ALREADY be pinned in mc->progress before commit!
	CHECK(tsc.sc.images[0].use_count > 0);
	CHECK(xrt_swapchain_wait_image(xsc, 0, 0) == XRT_TIMEOUT);

	// Commit moves Frame A from progress -> scheduled: pin transfers with zero drop.
	CHECK(xrt_comp_layer_commit(mc_xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count > 0);
	CHECK(xrt_swapchain_wait_image(xsc, 0, 0) == XRT_TIMEOUT);

	// Deliver Frame A into mc->delivered under list_and_timing_lock.
	os_mutex_lock(&env.msc.list_and_timing_lock);
	multi_compositor_deliver_any_frames(mc, frame_a.display_time_ns);
	os_mutex_unlock(&env.msc.list_and_timing_lock);
	CHECK(tsc.sc.images[0].use_count > 0);

	// WiVRn compositor pins Frame A into slot 0 for GPU read, then Worker 0 unpins slot 0.
	comp_layer_accum accum_a{};
	comp_layer_accum_begin(&accum_a, &frame_a);
	comp_layer_accum_projection(&accum_a, views, &proj_a);

	swapchain_pin_set slot0;
	CHECK(slot0.pin_layers(accum_a));
	slot0.unpin();

	// CRITICAL GAP: mc->delivered still holds Frame A so a repeated layer can still
	// read image 0. Direct wait_image(0) MUST still block/timeout.
	CHECK(tsc.sc.images[0].use_count > 0);
	CHECK(xrt_swapchain_wait_image(xsc, 15 * U_TIME_1MS_IN_NS, 0) == XRT_TIMEOUT);

	// Repeated layer: WiVRn submits Frame A again into slot 1.
	swapchain_pin_set slot1;
	CHECK(slot1.pin_layers(accum_a));

	// Client cycles images 1 and 2 via real acquire/wait/release without replacing
	// delivered, pushing pinned image 0 to the FIFO head ([0, 1, 2]).
	uint32_t tmp = UINT32_MAX;
	CHECK(xrt_swapchain_acquire_image(xsc, &tmp) == XRT_SUCCESS && tmp == 1);
	CHECK(xrt_swapchain_wait_image(xsc, 0, tmp) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, tmp) == XRT_SUCCESS);

	CHECK(xrt_swapchain_acquire_image(xsc, &tmp) == XRT_SUCCESS && tmp == 2);
	CHECK(xrt_swapchain_wait_image(xsc, 0, tmp) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, tmp) == XRT_SUCCESS);

	// Now pinned image 0 is at the FIFO head! Real acquire_image MUST skip pinned
	// image 0 and hand out free image 1 so the client can render Frame B immediately!
	uint32_t img_b = UINT32_MAX;
	CHECK(xrt_swapchain_acquire_image(xsc, &img_b) == XRT_SUCCESS && img_b == 1);
	CHECK(xrt_swapchain_wait_image(xsc, 0, img_b) == XRT_SUCCESS);
	CHECK(xrt_swapchain_release_image(xsc, img_b) == XRT_SUCCESS);

	// Start blocking waiter on image 0 while Frame B (image 1) is submitted & delivered.
	std::atomic<bool> waiter_done{false};
	std::atomic<xrt_result_t> wait_result{XRT_ERROR_VULKAN};
	std::thread client_waiter([&] {
		wait_result.store(xrt_swapchain_wait_image(xsc, XRT_INFINITE_DURATION, 0), std::memory_order_release);
		waiter_done.store(true, std::memory_order_release);
	});

	xrt_layer_frame_data frame_b{};
	frame_b.frame_id = 2;
	frame_b.display_time_ns = 2'000'000'000;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_b) == XRT_SUCCESS);
	xrt_layer_data proj_b = proj_a;
	proj_b.proj.v[0].sub.image_index = img_b;
	proj_b.proj.v[1].sub.image_index = img_b;
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_b) == XRT_SUCCESS);
	CHECK(xrt_comp_layer_commit(mc_xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID) == XRT_SUCCESS);

	// Deliver Frame B: mc->delivered pins image 1 and releases image 0, but slot 1
	// is still reading image 0 on GPU -> client waiter MUST stay blocked.
	os_mutex_lock(&env.msc.list_and_timing_lock);
	multi_compositor_deliver_any_frames(mc, frame_b.display_time_ns);
	os_mutex_unlock(&env.msc.list_and_timing_lock);
	CHECK(tsc.sc.images[1].use_count > 0);
	CHECK(tsc.sc.images[0].use_count == 1);
	std::this_thread::sleep_for(std::chrono::milliseconds(15));
	CHECK(!waiter_done.load(std::memory_order_acquire));

	// Repeated layer GPU read finishes -> slot 1 unpins -> client waiter unblocks!
	slot1.unpin();
	client_waiter.join();
	CHECK(waiter_done.load(std::memory_order_acquire));
	CHECK(wait_result.load(std::memory_order_acquire) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count == 0);

	// Verify 1-image static swapchain is NEVER pinned by multi_compositor (no deadlock).
	test_comp_swapchain static_tsc(1, true);
	xrt_swapchain * static_xsc = static_tsc.base();
	xrt_layer_frame_data frame_c{};
	frame_c.frame_id = 3;
	frame_c.display_time_ns = 3'000'000'000;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_c) == XRT_SUCCESS);
	xrt_layer_data quad_static{};
	quad_static.type = XRT_LAYER_QUAD;
	quad_static.quad.sub.image_index = 0;
	CHECK(xrt_comp_layer_quad(mc_xc, &dummy_dev, static_xsc, &quad_static) == XRT_SUCCESS);
	CHECK(static_tsc.sc.images[0].use_count == 0);
	CHECK(xrt_comp_layer_commit(mc_xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID) == XRT_SUCCESS);
	os_mutex_lock(&env.msc.list_and_timing_lock);
	multi_compositor_deliver_any_frames(mc, frame_c.display_time_ns);
	os_mutex_unlock(&env.msc.list_and_timing_lock);
	CHECK(static_tsc.sc.images[0].use_count == 0);
	CHECK(tsc.sc.images[1].use_count == 0);
	CHECK(xrt_swapchain_wait_image(static_xsc, 0, 0) == XRT_SUCCESS);

	// Verify aborted progress slot unpins cleanly when a new layer_begin arrives.
	xrt_layer_frame_data frame_abort{};
	frame_abort.frame_id = 4;
	frame_abort.display_time_ns = 4'000'000'000;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_abort) == XRT_SUCCESS);
	xrt_layer_data proj_abort = proj_a;
	proj_abort.proj.v[0].sub.image_index = 2;
	proj_abort.proj.v[1].sub.image_index = 2;
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_abort) == XRT_SUCCESS);
	CHECK(tsc.sc.images[2].use_count > 0);

	// Start a new frame without committing frame_abort -> image 2 must unpin!
	xrt_layer_frame_data frame_sched1{};
	frame_sched1.frame_id = 5;
	frame_sched1.display_time_ns = 1; // in the past -> replaceable in scheduled
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_sched1) == XRT_SUCCESS);
	CHECK(tsc.sc.images[2].use_count == 0);

	// Verify overwriting an undelivered scheduled slot unpins the replaced frame.
	xrt_layer_data proj_s1 = proj_a;
	proj_s1.proj.v[0].sub.image_index = 0;
	proj_s1.proj.v[1].sub.image_index = 0;
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_s1) == XRT_SUCCESS);
	CHECK(xrt_comp_layer_commit(mc_xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count > 0);

	xrt_layer_frame_data frame_sched2{};
	frame_sched2.frame_id = 6;
	frame_sched2.display_time_ns = 2;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_sched2) == XRT_SUCCESS);
	xrt_layer_data proj_s2 = proj_a;
	proj_s2.proj.v[0].sub.image_index = 2;
	proj_s2.proj.v[1].sub.image_index = 2;
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_s2) == XRT_SUCCESS);
	CHECK(xrt_comp_layer_commit(mc_xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count == 0);
	CHECK(tsc.sc.images[2].use_count > 0);

	// Verify end_session clears scheduled + delivered and unpins image 2.
	CHECK(xrt_comp_end_session(mc_xc) == XRT_SUCCESS);
	CHECK(tsc.sc.images[2].use_count == 0);

	// Verify destroy also unpins any active progress/scheduled/delivered pins cleanly.
	CHECK(xrt_comp_begin_session(mc_xc, &bsi) == XRT_SUCCESS);
	xrt_layer_frame_data frame_teardown{};
	frame_teardown.frame_id = 7;
	frame_teardown.display_time_ns = 7'000'000'000;
	CHECK(xrt_comp_layer_begin(mc_xc, &frame_teardown) == XRT_SUCCESS);
	CHECK(xrt_comp_layer_projection(mc_xc, &dummy_dev, views, &proj_s2) == XRT_SUCCESS);
	CHECK(tsc.sc.images[2].use_count > 0);

	xrt_comp_destroy(&mc_xc);
	CHECK(tsc.sc.images[0].use_count == 0);
	CHECK(tsc.sc.images[1].use_count == 0);
	CHECK(tsc.sc.images[2].use_count == 0);
	CHECK(xsc->reference.count == 1);
	CHECK(static_xsc->reference.count == 1);
	return true;
}

// Regression test for P1.2 & P2.3: strong reference acquired at layer_* time
// keeps a swapchain alive even if the client destroys it before layer_commit,
// and out-of-range image indices are rejected without leaving partial pins.
bool test_pin_layer_early_ref_and_invalid_index_rejection()
{
	mock_swapchain no_hooks(2, false);
	mock_swapchain valid_sc(2, true);
	mock_swapchain retiring_sc(2, true);

	comp_layer_accum accum{};
	xrt_layer_frame_data frame_data{};
	comp_layer_accum_begin(&accum, &frame_data);

	xrt_layer_data q1{};
	q1.type = XRT_LAYER_QUAD;
	q1.quad.sub.image_index = 0;
	comp_layer_accum_quad(&accum, &no_hooks.base, &q1);

	xrt_layer_data q2{};
	q2.type = XRT_LAYER_QUAD;
	q2.quad.sub.image_index = 1;
	comp_layer_accum_quad(&accum, &retiring_sc.base, &q2);

	// Acquire pins incrementally during layer_* (simulating transfer_layers_locked).
	swapchain_pin_set pending_pins;
	CHECK(pending_pins.pin_layer(accum.layers[0]));
	CHECK(pending_pins.pin_layer(accum.layers[1]));
	CHECK(no_hooks.base.reference.count == 2);
	CHECK(retiring_sc.base.reference.count == 2);
	CHECK(retiring_sc.use_counts[1].load() == 1);

	// Client drops its reference BEFORE layer_commit runs (P1.2 race window).
	xrt_swapchain * client_ref = &retiring_sc.base;
	xrt_swapchain_reference(&client_ref, nullptr);
	CHECK(retiring_sc.base.reference.count == 1);
	CHECK(retiring_sc.destroy_calls.load() == 0);

	// Transfer owned pins into a submission slot without re-reffing borrowed pointers.
	{
		swapchain_pin_set slot = std::move(pending_pins);
		CHECK(!pending_pins.has_pins());
		CHECK(slot.count() == 2);
		CHECK(retiring_sc.destroy_calls.load() == 0);
		// Scope exit unpins slot: dec_image_use must run BEFORE destroy.
	}

	CHECK(no_hooks.base.reference.count == 1);
	CHECK(retiring_sc.use_counts[1].load() == 0);
	CHECK(retiring_sc.total_incs.load() == 1);
	CHECK(retiring_sc.total_decs.load() == 1);
	CHECK(retiring_sc.destroy_calls.load() == 1);
	CHECK(!retiring_sc.destroyed_with_nonzero_use.load());

	// P2.3: invalid image_index >= image_count must be rejected cleanly with
	// zero leaked pins or references.
	comp_layer_accum bad_accum{};
	comp_layer_accum_begin(&bad_accum, &frame_data);
	xrt_layer_data good_quad{};
	good_quad.type = XRT_LAYER_QUAD;
	good_quad.quad.sub.image_index = 0;
	comp_layer_accum_quad(&bad_accum, &valid_sc.base, &good_quad);

	xrt_layer_data bad_quad{};
	bad_quad.type = XRT_LAYER_QUAD;
	bad_quad.quad.sub.image_index = 5; // >= image_count (2)
	comp_layer_accum_quad(&bad_accum, &valid_sc.base, &bad_quad);

	CHECK(!swapchain_pin_set::validate_layer(bad_accum.layers[1]));
	CHECK(!swapchain_pin_set::validate_layers(bad_accum));

	swapchain_pin_set reject_slot;
	CHECK(!reject_slot.pin_layer(bad_accum.layers[1]));
	CHECK(!reject_slot.pin_layers(bad_accum));
	CHECK(!reject_slot.has_pins());
	CHECK(valid_sc.total_incs.load() == 0);
	CHECK(valid_sc.total_decs.load() == 0);
	CHECK(valid_sc.base.reference.count == 1);
	return true;
}

#if defined(WIVRN_TEST_IPC_SERVER) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
bool is_fd_closed(int fd)
{
	return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

bool test_ipc_layer_sync_fd_cleanup_on_errors()
{
	ipc_server server{};
	server.log_level = U_LOGGING_WARN;
	ipc_client_state ics{};
	ics.server = &server;
	ics.xc = nullptr;

	// Case 1: ics->xc == NULL must close all received sync fds.
	int fds1[2] = {-1, -1};
	CHECK(pipe(fds1) == 0);
	xrt_graphics_sync_handle_t handles1[2] = {fds1[0], fds1[1]};
	uint32_t free_slot = 0;
	xrt_result_t ret = ipc_handle_compositor_layer_sync(&ics, 0, &free_slot, handles1, 2);
	CHECK(ret == XRT_ERROR_IPC_SESSION_NOT_CREATED);
	CHECK(is_fd_closed(fds1[0]));
	CHECK(is_fd_closed(fds1[1]));

	// Heap-allocate ~6.6 MiB ipc_shared_memory fixture (P2.5).
	auto ism = std::make_unique<ipc_shared_memory>();
	ics.server_thread_index = 0;
	server.isms[0] = ism.get();

	// Case 2: invalid slot_id must close all received sync fds.
	static int begin_calls = 0;
	static xrt_result_t begin_result = XRT_SUCCESS;
	static xrt_result_t commit_result = XRT_SUCCESS;
	static int commit_calls = 0;
	begin_calls = 0;
	begin_result = XRT_SUCCESS;
	commit_result = XRT_SUCCESS;
	commit_calls = 0;

	xrt_compositor dummy_xc{};
	dummy_xc.layer_begin = [](xrt_compositor *, const xrt_layer_frame_data *) -> xrt_result_t {
		begin_calls++;
		return begin_result;
	};
	dummy_xc.layer_commit = [](xrt_compositor *, xrt_graphics_sync_handle_t h) -> xrt_result_t {
		commit_calls++;
		u_graphics_sync_unref(&h);
		return commit_result;
	};
	ics.xc = &dummy_xc;

	int fds2[2] = {-1, -1};
	CHECK(pipe(fds2) == 0);
	xrt_graphics_sync_handle_t handles2[1] = {fds2[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, IPC_MAX_SLOTS, &free_slot, handles2, 1);
	CHECK(ret == XRT_ERROR_IPC_FAILURE);
	CHECK(begin_calls == 0);
	CHECK(is_fd_closed(fds2[0]));
	close(fds2[1]);

	// Case 3: valid layer type (XRT_LAYER_QUAD) with invalid xdev/swapchain
	// must fail validation BEFORE layer_begin (no dirty compositor state) and close sync fd.
	ism->slots[0].layer_count = 1;
	ism->slots[0].layers[0].data.type = XRT_LAYER_QUAD;
	ism->slots[0].layers[0].xdev_id = 99;
	ism->slots[0].layers[0].swapchain_ids[0] = 0; // ics.xscs[0] == NULL
	int fds3[2] = {-1, -1};
	CHECK(pipe(fds3) == 0);
	xrt_graphics_sync_handle_t handles3[1] = {fds3[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, 0, &free_slot, handles3, 1);
	CHECK(ret == XRT_ERROR_IPC_FAILURE);
	CHECK(begin_calls == 0);
	CHECK(commit_calls == 0);
	CHECK(is_fd_closed(fds3[0]));
	close(fds3[1]);

	// Case 4: xrt_comp_layer_begin failure closes sync fd and propagates error.
	ism->slots[0].layer_count = 0;
	begin_result = XRT_ERROR_VULKAN;
	int fds4[2] = {-1, -1};
	CHECK(pipe(fds4) == 0);
	xrt_graphics_sync_handle_t handles4[1] = {fds4[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, 0, &free_slot, handles4, 1);
	CHECK(ret == XRT_ERROR_VULKAN);
	CHECK(begin_calls == 1);
	CHECK(commit_calls == 0);
	CHECK(is_fd_closed(fds4[0]));
	close(fds4[1]);

	// Case 5: xrt_comp_layer_commit error is propagated without double-closing handle.
	begin_result = XRT_SUCCESS;
	commit_result = XRT_ERROR_NATIVE_HANDLE_FENCE_ERROR;
	int fds5[2] = {-1, -1};
	CHECK(pipe(fds5) == 0);
	xrt_graphics_sync_handle_t handles5[1] = {fds5[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, 0, &free_slot, handles5, 1);
	CHECK(ret == XRT_ERROR_NATIVE_HANDLE_FENCE_ERROR);
	CHECK(commit_calls == 1);
	CHECK(is_fd_closed(fds5[0]));
	close(fds5[1]);

	return true;
}
#endif

} // namespace

int main()
{
	if (!test_comp_swapchain_bounds_and_timeouts())
		return 1;
	if (!test_comp_swapchain_blocking_and_overlapping_wakeup())
		return 1;
	if (!test_comp_swapchain_no_double_unlock_under_contention(true))
		return 1;
	if (!test_comp_swapchain_no_double_unlock_under_contention(false))
		return 1;
	if (!test_pin_set_normal_and_dedup_layers())
		return 1;
	if (!test_fifo_acquire_skips_pinned_and_preserves_order())
		return 1;
	if (!test_multi_delivered_protects_gap_before_repeated_layer())
		return 1;
	if (!test_pin_layer_early_ref_and_invalid_index_rejection())
		return 1;
#if defined(WIVRN_TEST_IPC_SERVER) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	if (!test_ipc_layer_sync_fd_cleanup_on_errors())
		return 1;
#endif
	std::cout << "test_swapchain_pinning: all checks passed\n";
	return 0;
}
