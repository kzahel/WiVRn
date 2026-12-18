// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor/swapchain_pin.h"

#include "os/os_threading.h"
#include "util/comp_swapchain.h"
#include "util/u_time.h"
#include "xrt/xrt_defines.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#if defined(WIVRN_TEST_IPC_SERVER)
#include "xrt/xrt_instance.h"

extern "C" xrt_result_t
xrt_instance_create(struct xrt_instance_info * ii, struct xrt_instance ** out_xinst)
{
	(void)ii;
	(void)out_xinst;
	return XRT_ERROR_NOT_IMPLEMENTED;
}
#endif

#if defined(WIVRN_TEST_IPC_SERVER) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
#include "server/ipc_server.h"
#include "ipc_server_generated.h"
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
		sc.vk = &vk;
		sc.base.base.reference.count = 1;
		sc.base.base.image_count = image_count;
		sc.base.base.inc_image_use = comp_swapchain_inc_image_use;
		sc.base.base.dec_image_use = comp_swapchain_dec_image_use;
		sc.base.base.wait_image = comp_swapchain_wait_image;
		sc.base.base.destroy = [](xrt_swapchain *) {};

		for (uint32_t i = 0; i < image_count; ++i)
		{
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

	// Two contender threads verify mutual exclusion on use_mutex while
	// inc/dec repeatedly transition use_count 1 -> 0. A double-unlock bug in
	// dec_image_use would unlock a contender's held mutex and allow both
	// contenders into the critical section simultaneously (or fail unlock).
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

	// Stereo projection depth layer sharing color_sc[1] across both eyes,
	// with separate depth indices depth_sc[0] and depth_sc[2].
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

	// Passthrough layer has no swapchain.
	accum.layers[accum.layer_count].data.type = XRT_LAYER_PASSTHROUGH;
	accum.layer_count++;

	swapchain_pin_set slot;
	slot.pin_layers(accum);

	CHECK(slot.has_pins());
	CHECK(slot.count() == 6); // color[1], depth[0], depth[2], quad[1], cyl[0], eq2[1]
	CHECK(color_sc.use_counts[1].load() == 1);
	CHECK(color_sc.base.reference.count == 2);
	CHECK(depth_sc.use_counts[0].load() == 1);
	CHECK(depth_sc.use_counts[2].load() == 1);
	CHECK(depth_sc.base.reference.count == 3);
	CHECK(quad_sc.use_counts[1].load() == 1);
	CHECK(cyl_sc.use_counts[0].load() == 1);
	CHECK(eq2_sc.use_counts[1].load() == 1);

	// Concurrent & repeated unpin calls must decrement exactly once.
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

bool test_repeated_layer_overlapping_slots_blocks_client_overwrite()
{
	test_comp_swapchain tsc(3, true);
	xrt_swapchain * xsc = tsc.base();

	comp_layer_accum accum{};
	xrt_layer_frame_data frame_data{};
	comp_layer_accum_begin(&accum, &frame_data);

	xrt_swapchain * views[XRT_MAX_VIEWS] = {xsc, xsc};
	xrt_layer_data proj{};
	proj.type = XRT_LAYER_PROJECTION;
	proj.view_count = 2;
	proj.proj.v[0].sub.image_index = 0;
	proj.proj.v[1].sub.image_index = 0;
	comp_layer_accum_projection(&accum, views, &proj);

	swapchain_pin_set slot0;
	swapchain_pin_set slot1;

	// Frame 1 commits image 0 into slot0.
	slot0.pin_layers(accum);
	CHECK(tsc.sc.images[0].use_count == 1);
	CHECK(xsc->reference.count == 2);

	// Client trying to reuse image 0 immediately must time out.
	CHECK(xrt_swapchain_wait_image(xsc, 10 * U_TIME_1MS_IN_NS, 0) == XRT_TIMEOUT);

	// Frame 2 repeats the same layer (image 0) into slot1 while slot0 is still in flight.
	slot1.pin_layers(accum);
	CHECK(tsc.sc.images[0].use_count == 2);
	CHECK(xsc->reference.count == 3);

	std::atomic<bool> waiter_done{false};
	std::atomic<xrt_result_t> wait_result{XRT_ERROR_VULKAN};
	std::thread client_waiter([&] {
		wait_result.store(xrt_swapchain_wait_image(xsc, XRT_INFINITE_DURATION, 0), std::memory_order_release);
		waiter_done.store(true, std::memory_order_release);
	});

	// Slot 0 finishes GPU read and unpins; repeated layer in slot 1 is still active -> client stays blocked.
	slot0.unpin();
	CHECK(tsc.sc.images[0].use_count == 1);
	std::this_thread::sleep_for(std::chrono::milliseconds(15));
	CHECK(!waiter_done.load(std::memory_order_acquire));

	// Slot 1 finishes GPU read and unpins -> client unblocks immediately.
	slot1.unpin();
	client_waiter.join();

	CHECK(waiter_done.load(std::memory_order_acquire));
	CHECK(wait_result.load(std::memory_order_acquire) == XRT_SUCCESS);
	CHECK(tsc.sc.images[0].use_count == 0);
	CHECK(xsc->reference.count == 1);
	return true;
}

bool test_pin_set_edge_cases_and_teardown()
{
	// 1. Swapchain without inc/dec hooks: holds reference safely without crashing.
	mock_swapchain no_hooks(2, false);
	// 2. Normal swapchain with out-of-range image_index: skips inc/dec, holds ref cleanly.
	mock_swapchain oob_sc(2, true);
	// 3. Swapchain whose client reference drops while pinned: destroy must run
	//    only AFTER dec_image_use brings use_count back to 0.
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
	q2.quad.sub.image_index = 5; // >= image_count (2)
	comp_layer_accum_quad(&accum, &oob_sc.base, &q2);

	xrt_layer_data q3{};
	q3.type = XRT_LAYER_QUAD;
	q3.quad.sub.image_index = 1;
	comp_layer_accum_quad(&accum, &retiring_sc.base, &q3);

	{
		swapchain_pin_set slot;
		slot.pin_layers(accum);

		CHECK(no_hooks.base.reference.count == 2);
		CHECK(oob_sc.base.reference.count == 2);
		CHECK(oob_sc.total_incs.load() == 0);
		CHECK(retiring_sc.base.reference.count == 2);
		CHECK(retiring_sc.use_counts[1].load() == 1);

		// Simulate client destroying retiring_sc while compositor still pins image 1.
		xrt_swapchain * client_ref = &retiring_sc.base;
		xrt_swapchain_reference(&client_ref, nullptr);
		CHECK(retiring_sc.base.reference.count == 1);
		CHECK(retiring_sc.destroy_calls.load() == 0);
		// Destructor of slot must unpin everything cleanly on scope exit.
	}

	CHECK(no_hooks.base.reference.count == 1);
	CHECK(oob_sc.base.reference.count == 1);
	CHECK(oob_sc.total_incs.load() == 0);
	CHECK(oob_sc.total_decs.load() == 0);
	CHECK(retiring_sc.use_counts[1].load() == 0);
	CHECK(retiring_sc.total_incs.load() == 1);
	CHECK(retiring_sc.total_decs.load() == 1);
	CHECK(retiring_sc.destroy_calls.load() == 1);
	CHECK(!retiring_sc.destroyed_with_nonzero_use.load());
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

	// Case 2: invalid slot_id must close all received sync fds.
	xrt_compositor dummy_xc{};
	dummy_xc.layer_begin = [](xrt_compositor *, const xrt_layer_frame_data *) { return XRT_SUCCESS; };
	ics.xc = &dummy_xc;
	int fds2[2] = {-1, -1};
	CHECK(pipe(fds2) == 0);
	xrt_graphics_sync_handle_t handles2[1] = {fds2[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, IPC_MAX_SLOTS, &free_slot, handles2, 1);
	CHECK(ret == XRT_ERROR_IPC_FAILURE);
	CHECK(is_fd_closed(fds2[0]));
	close(fds2[1]);

	// Case 3: _update_layers failure must close the saved sync fd.
	ipc_shared_memory ism{};
	ism.slots[0].layer_count = 1;
	ism.slots[0].layers[0].data.type = static_cast<xrt_layer_type>(9999);
	ics.server_thread_index = 0;
	server.isms[0] = &ism;
	int fds3[2] = {-1, -1};
	CHECK(pipe(fds3) == 0);
	xrt_graphics_sync_handle_t handles3[1] = {fds3[0]};
	ret = ipc_handle_compositor_layer_sync(&ics, 0, &free_slot, handles3, 1);
	CHECK(ret != XRT_SUCCESS);
	CHECK(is_fd_closed(fds3[0]));
	close(fds3[1]);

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
	if (!test_repeated_layer_overlapping_slots_blocks_client_overwrite())
		return 1;
	if (!test_pin_set_edge_cases_and_teardown())
		return 1;
#if defined(WIVRN_TEST_IPC_SERVER) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	if (!test_ipc_layer_sync_fd_cleanup_on_errors())
		return 1;
#endif
	std::cout << "test_swapchain_pinning: all checks passed\n";
	return 0;
}
