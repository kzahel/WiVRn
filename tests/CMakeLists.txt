# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(test_pose_list
    test_pose_list.cpp
    ../server/driver/pose_list.cpp
    ../server/driver/clock_offset.cpp
)
target_include_directories(test_pose_list PRIVATE ../server)
target_link_libraries(test_pose_list PRIVATE
    aux_math aux_os aux_util xrt-external-openxr xrt-interfaces
    Eigen3::Eigen wivrn-common wivrn-external
)
add_test(NAME test_pose_list COMMAND test_pose_list)

add_executable(test_videotoolbox_options test_videotoolbox_options.cpp)
target_include_directories(test_videotoolbox_options PRIVATE ../server)
target_link_libraries(test_videotoolbox_options PRIVATE xrt-external-openxr wivrn-common)
add_test(NAME test_videotoolbox_options COMMAND test_videotoolbox_options)

add_executable(test_swapchain_pinning
    test_swapchain_pinning.cpp
)
target_include_directories(test_swapchain_pinning PRIVATE ../server)
target_link_libraries(test_swapchain_pinning PRIVATE
    comp_util comp_multi aux_vk aux_os aux_util xrt-interfaces Vulkan::Vulkan
)
if(TARGET ipc_server)
    target_compile_definitions(test_swapchain_pinning PRIVATE WIVRN_TEST_IPC_SERVER)
    target_link_libraries(test_swapchain_pinning PRIVATE ipc_server ipc_shared)
endif()
add_test(NAME test_swapchain_pinning COMMAND test_swapchain_pinning)
set_tests_properties(test_swapchain_pinning PROPERTIES TIMEOUT 30)
