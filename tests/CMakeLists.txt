# Copyright 2018-2024, Collabora, Ltd.
# Copyright 2024-2026, NVIDIA CORPORATION.
#
# SPDX-License-Identifier: BSL-1.0

set(tests
    tests_cxx_wrappers
    tests_deque
    tests_generic_callbacks
    tests_glue_device
    tests_glue_frameserver
    tests_glue_traits
    tests_history_buf
    tests_id_ringbuffer
    tests_imu_3dof_gyro_bias
    tests_json
    tests_lowpass_float
    tests_lowpass_integer
    tests_pacing
    tests_pacing_screen
    tests_quatexpmap
    tests_quat_change_of_basis
    tests_quat_swing_twist
    tests_rational
    tests_relation_chain
    tests_vector
    tests_worker
    tests_pose
    tests_vec3_angle
    tests_clock_tracking
	)
if(XRT_HAVE_D3D11)
	list(APPEND tests tests_aux_d3d_d3d11 tests_comp_client_d3d11)
endif()
if(XRT_HAVE_D3D12)
	list(APPEND tests tests_aux_d3d_d3d12 tests_comp_client_d3d12)
endif()
if(XRT_HAVE_VULKAN)
	list(
		APPEND
		tests
		tests_comp_client_vulkan
		tests_uv_to_tangent
		tests_render_pipeline_cache
		)
endif()
if(XRT_FEATURE_OPENXR)
	list(APPEND tests tests_input_transform tests_oxr_client_device)
endif()
if(XRT_FEATURE_OPENXR
   AND XRT_FEATURE_OPENXR_HEADLESS
   AND XRT_FEATURE_OPENXR_USER_PRESENCE
	)
	list(APPEND tests tests_oxr_presence)
endif()
if(XRT_HAVE_OPENGL
   AND XRT_HAVE_OPENGL_GLX
   AND XRT_HAVE_SDL2
   AND (WIN32 OR VK_USE_PLATFORM_XLIB_XRANDR_EXT)
	)
	set(_have_opengl_test ON)
	list(APPEND tests tests_comp_client_opengl)
endif()
if(XRT_BUILD_DRIVER_HANDTRACKING)
	list(APPEND tests tests_levenbergmarquardt)
endif()
list(APPEND tests tests_t_plane)
if(TARGET comp_multi AND XRT_HAVE_LINUX)
	list(APPEND tests tests_comp_multi_repeat)
endif()
if(XRT_BUILD_DRIVER_SCREEN3D)
	list(APPEND tests tests_screen3d)
endif()
if(XRT_BUILD_DRIVER_XREAL_AIR)
	list(APPEND tests tests_xreal_air_camera_decode tests_xreal_air_camera_pairing
	     tests_xreal_air_gyro_bias_store tests_xreal_air_slam tests_xreal_air_flight
	     )
endif()
if(TARGET ipc_server)
	list(APPEND tests tests_ipc_presence tests_ipc_thread_shutdown)
endif()

foreach(testname ${tests})
	add_executable(${testname} ${testname}.cpp)
	target_link_libraries(${testname} PRIVATE xrt-external-catch2)
	target_link_libraries(${testname} PRIVATE aux_util)
	add_test(NAME ${testname} COMMAND ${testname} --success --allow-running-no-tests)
	set_target_properties(${testname} PROPERTIES FOLDER monado_tests)
endforeach()

# For tests that require more than just aux_util, link those other libs down here.

target_link_libraries(tests_cxx_wrappers PRIVATE xrt-interfaces)
target_link_libraries(tests_glue_device PRIVATE xrt-interfaces aux_glue)
target_link_libraries(tests_glue_frameserver PRIVATE xrt-interfaces aux_glue)
target_link_libraries(tests_glue_traits PRIVATE xrt-interfaces aux_glue)
target_link_libraries(tests_history_buf PRIVATE aux_math)
target_link_libraries(tests_imu_3dof_gyro_bias PRIVATE aux_math)
target_link_libraries(tests_lowpass_float PRIVATE aux_math)
target_link_libraries(tests_lowpass_integer PRIVATE aux_math)
target_link_libraries(tests_quatexpmap PRIVATE xrt-external-tinyceres aux_math)
target_link_libraries(tests_rational PRIVATE aux_math)
target_link_libraries(tests_relation_chain PRIVATE aux_math)
target_link_libraries(tests_pose PRIVATE aux_math)
target_link_libraries(tests_quat_change_of_basis PRIVATE aux_math)
target_link_libraries(tests_quat_swing_twist PRIVATE aux_math)
target_link_libraries(tests_vec3_angle PRIVATE aux_math)
target_link_libraries(tests_clock_tracking PRIVATE aux_math)

if(TARGET comp_multi AND XRT_HAVE_LINUX)
	target_link_libraries(tests_comp_multi_repeat PRIVATE comp_multi aux_os xrt-interfaces)
endif()

if(XRT_BUILD_DRIVER_SCREEN3D)
	target_link_libraries(tests_screen3d PRIVATE drv_screen3d aux_os xrt-interfaces)
	target_include_directories(tests_screen3d PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers)
endif()

if(XRT_BUILD_DRIVER_XREAL_AIR)
	target_link_libraries(tests_xreal_air_gyro_bias_store PRIVATE drv_xreal_air aux_math aux_os)
	target_include_directories(
		tests_xreal_air_gyro_bias_store PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers
		)
	target_link_libraries(tests_xreal_air_flight PRIVATE drv_xreal_air aux_math aux_os)
	target_include_directories(tests_xreal_air_flight PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers)
endif()

if(XRT_BUILD_DRIVER_HANDTRACKING)
	target_link_libraries(
		tests_levenbergmarquardt
		PRIVATE
			aux_math
			t_ht_mercury_includes
			t_ht_mercury_kine_lm_includes
			t_ht_mercury
			t_ht_mercury_kine_lm
		)
endif()

if(XRT_HAVE_D3D11)
	target_link_libraries(tests_aux_d3d_d3d11 PRIVATE aux_d3d)
	target_link_libraries(tests_comp_client_d3d11 PRIVATE comp_client comp_mock)
endif()

if(XRT_HAVE_D3D12)
	target_link_libraries(tests_aux_d3d_d3d12 PRIVATE aux_d3d)
	target_link_libraries(tests_comp_client_d3d12 PRIVATE comp_client comp_mock)
endif()

if(XRT_HAVE_VULKAN)
	target_link_libraries(
		tests_comp_client_vulkan PRIVATE comp_client comp_mock comp_util aux_vk
		)
	target_link_libraries(tests_uv_to_tangent PRIVATE aux_render)
	target_link_libraries(
		tests_render_pipeline_cache
		PRIVATE
			aux_render_cache
			comp_util
			aux_vk
			aux_shaders
			xrt-interfaces
		)
	get_target_property(_aux_shaders_binary_dir aux_shaders BINARY_DIR)
	target_include_directories(
		tests_render_pipeline_cache SYSTEM PRIVATE ${_aux_shaders_binary_dir}
		)
	add_dependencies(tests_render_pipeline_cache aux_shaders render_shader_specialization)
endif()

if(XRT_FEATURE_OPENXR)
	target_link_libraries(
		tests_input_transform PRIVATE st_oxr xrt-interfaces xrt-external-openxr
		)
	target_link_libraries(
		tests_oxr_client_device PRIVATE st_oxr xrt-interfaces xrt-external-openxr
		)
endif()
if(TARGET tests_oxr_presence)
	target_link_libraries(
		tests_oxr_presence PRIVATE st_oxr base xrt-interfaces xrt-external-openxr
		)
	set_tests_properties(tests_oxr_presence PROPERTIES TIMEOUT 60)
endif()
if(_have_opengl_test)
	target_link_libraries(
		tests_comp_client_opengl PRIVATE comp_client comp_mock aux_ogl SDL2::SDL2
		)
	target_include_directories(tests_comp_client_opengl PRIVATE SDL2::SDL2)
endif()

if(XRT_HAVE_VULKAN AND XRT_HAVE_D3D11)
	target_link_libraries(tests_aux_d3d_d3d11 PRIVATE comp_util aux_vk)
endif()

if(XRT_HAVE_VULKAN AND XRT_HAVE_D3D12)
	target_link_libraries(tests_aux_d3d_d3d12 PRIVATE comp_util aux_vk)
endif()

if(XRT_BUILD_DRIVER_XREAL_AIR)
	# The decoder is dependency free, build it straight into the test.
	target_sources(
		tests_xreal_air_camera_decode
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/xreal_air/xreal_air_camera_decode.c
		)
	target_include_directories(
		tests_xreal_air_camera_decode PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers
		)
	target_sources(
		tests_xreal_air_camera_pairing
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/xreal_air/xreal_air_camera_pairing.c
		)
	target_include_directories(
		tests_xreal_air_camera_pairing PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers
		)
	# The 6DoF calibration conversion and pose hand-over are pure, build them straight in.
	target_sources(
		tests_xreal_air_slam
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/xreal_air/xreal_air_slam_calib.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/xreal_air/xreal_air_pose_blend.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/xreal_air/xreal_air_slam_guard.c
		)
	target_include_directories(tests_xreal_air_slam PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers)
	target_link_libraries(tests_xreal_air_slam PRIVATE aux_math xrt-interfaces)
endif()

# The plane map and query answering are pure, build them straight in.
target_sources(
	tests_t_plane PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary/tracking/t_plane_map.cpp
			      ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary/tracking/t_plane_detections.c
	)
target_link_libraries(tests_t_plane PRIVATE aux_math xrt-interfaces)

if(TARGET ipc_server)
	target_sources(
		tests_ipc_thread_shutdown
		PRIVATE ../src/xrt/ipc/server/ipc_server_thread_shutdown.c
		)
	target_link_libraries(tests_ipc_thread_shutdown PRIVATE ipc_shared aux_os base)
	set_tests_properties(tests_ipc_thread_shutdown PROPERTIES TIMEOUT 10)

	target_sources(tests_ipc_presence PRIVATE ../src/xrt/ipc/server/ipc_server_presence.c)
	target_link_libraries(tests_ipc_presence PRIVATE ipc_shared aux_os)
	set_tests_properties(tests_ipc_presence PROPERTIES TIMEOUT 120)
endif()
