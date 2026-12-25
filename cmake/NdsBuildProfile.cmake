include_guard(GLOBAL)

set(NDS_BUILD_PROFILE "quick" CACHE STRING "Engine build: quick, review, release, lle, faithful, qa-stop-on-miss")
set_property(CACHE NDS_BUILD_PROFILE PROPERTY STRINGS quick review release lle faithful qa-stop-on-miss)
if(NOT NDS_BUILD_PROFILE MATCHES "^(quick|review|release|lle|faithful|qa-stop-on-miss)$")
    message(FATAL_ERROR "Unknown NDS_BUILD_PROFILE: ${NDS_BUILD_PROFILE}")
endif()
set(NDS_DEEP_TRACE_SWITCH OFF CACHE INTERNAL "Per-access trace payloads can be switched at run time" FORCE)
set(NDS_REVIEW_INTERFACE OFF CACHE INTERNAL "Private optimized owner review connection" FORCE)
if(NDS_BUILD_PROFILE STREQUAL "release")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Engine build quality" FORCE)
    set(NDS_DIAGNOSTIC_RINGS OFF CACHE INTERNAL "Development rings and listener" FORCE)
    set(NDS_LEAN_DIAGNOSTICS ON CACHE BOOL "Disable development sampling" FORCE)
elseif(NDS_BUILD_PROFILE STREQUAL "review")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Engine build quality" FORCE)
    set(NDS_DIAGNOSTIC_RINGS OFF CACHE INTERNAL "Development rings and listener" FORCE)
    set(NDS_LEAN_DIAGNOSTICS ON CACHE BOOL "Disable development sampling" FORCE)
    set(NDS_REVIEW_INTERFACE ON CACHE INTERNAL "Private optimized owner review connection" FORCE)
elseif(NDS_BUILD_PROFILE STREQUAL "faithful")
    # `lle` at playing speed: no HLE services and the reference geometry
    # engine, optimized, with the development listener kept. Titles that use a
    # presentation plugin (plugin_api/) build this one: the plugin's 3D hooks
    # live in the reference geometry engine and the compute renderer.
    # The per-access trace payloads keep every RAM access on the slow bus
    # path (about 3 ms a frame), so a window starts with them off; --serve
    # records them, and the `deep_trace` command switches them.
    set(NDS_DEEP_TRACE_SWITCH ON CACHE INTERNAL "Per-access trace payloads can be switched at run time" FORCE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Engine build quality" FORCE)
    set(NDS_DIAGNOSTIC_RINGS ON CACHE INTERNAL "Development rings and listener" FORCE)
    set(NDS_LEAN_DIAGNOSTICS OFF CACHE BOOL "Disable development sampling" FORCE)
else()
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Engine build quality" FORCE)
    set(NDS_DIAGNOSTIC_RINGS ON CACHE INTERNAL "Development rings and listener" FORCE)
    set(NDS_LEAN_DIAGNOSTICS OFF CACHE BOOL "Disable development sampling" FORCE)
endif()
if(NDS_BUILD_PROFILE MATCHES "^(lle|faithful)$")
    set(NDS_3D_GEOMETRY REFERENCE CACHE STRING "Geometry implementation" FORCE)
    set(_nds_service_implementation LLE)
    set(NDS_CAPTURE_VIEW_REUSE OFF CACHE BOOL "Reuse immutable capture views" FORCE)
else()
    set(NDS_3D_GEOMETRY NATIVE CACHE STRING "Geometry implementation" FORCE)
    set(_nds_service_implementation HLE)
    set(NDS_CAPTURE_VIEW_REUSE ON CACHE BOOL "Reuse immutable capture views" FORCE)
endif()
foreach(_nds_service NDS_MKDS_IMPLEMENTATION NDS_MKDS_MODEL_IMPLEMENTATION
                     NDS_MKDS_STREAM_IMPLEMENTATION NDS_MKDS_CARD_PIO_IMPLEMENTATION
                     NDS_MPH_MATH_IMPLEMENTATION NDS_MPH_SUBMIT_IMPLEMENTATION)
    set(${_nds_service} "${_nds_service_implementation}" CACHE STRING "Engine service implementation" FORCE)
endforeach()
message(STATUS "DS engine profile: ${NDS_BUILD_PROFILE}; development rings: ${NDS_DIAGNOSTIC_RINGS}; private review interface: ${NDS_REVIEW_INTERFACE}")
