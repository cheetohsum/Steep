# Headless checks shared by all packaged builds. Keep the default developer
# build unchanged and avoid linking the application or initializing GTK.
find_package(Threads REQUIRED)

function(steep_parity_test name)
    set(exclude "")
    if(NOT STEEP_BUILD_PROFILE_TESTS)
        set(exclude EXCLUDE_FROM_ALL)
    endif()
    set(target "steep-${name}-tests")
    add_executable(${target} ${exclude} ${ARGN})
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${target} PRIVATE Threads::Threads)
    set_property(DIRECTORY APPEND PROPERTY STEEP_PARITY_TARGETS "${target}")
endfunction()

steep_parity_test(browser-work ../tools/browser_work_tests.cc)
steep_parity_test(browser-bulk ../tools/browser_bulk_tests.cc)
steep_parity_test(folder-refresh ../tools/folder_refresh_tests.cc)
steep_parity_test(byte-histogram ../tools/byte_histogram_tests.cc)
steep_parity_test(album-scan ../tools/album_scan_tests.cc)
steep_parity_test(sidecar-scan ../tools/sidecar_scan_tests.cc)
target_link_libraries(steep-sidecar-scan-tests PRIVATE PkgConfig::GLIBMM)
steep_parity_test(profile-folders ../tools/profile_folders_tests.cc)
target_link_libraries(steep-profile-folders-tests PRIVATE PkgConfig::GLIBMM)
steep_parity_test(denoise-transform ../tools/denoise_transform_tests.cc)
target_link_libraries(steep-denoise-transform-tests PRIVATE PkgConfig::FFTW3F)
steep_parity_test(xtrans-fast ../tools/xtrans_fast_tests.cc)
steep_parity_test(xtrans-combine ../tools/xtrans_combine_tests.cc)
steep_parity_test(edit-state ../tools/edit_state_tests.cc)
steep_parity_test(slider-pacing ../tools/slider_pacing_tests.cc)
target_link_libraries(steep-slider-pacing-tests PRIVATE PkgConfig::GTKMM)
steep_parity_test(shortcut-digit ../tools/shortcut_digit_tests.cc)
target_link_libraries(steep-shortcut-digit-tests PRIVATE PkgConfig::GTKMM)
steep_parity_test(autoedit-look ../tools/autoedit_look_tests.cc)
steep_parity_test(film-remap ../tools/film_remap_tests.cc)
steep_parity_test(album-preview-cache ../tools/album_preview_cache_tests.cc)
target_link_libraries(steep-album-preview-cache-tests PRIVATE PkgConfig::GLIBMM)
steep_parity_test(mask-sampling ../tools/mask_sampling_tests.cc ../rtengine/maskpaint.cc)
target_link_libraries(steep-mask-sampling-tests PRIVATE PkgConfig::GLIBMM)
steep_parity_test(queue-preview ../tools/queue_preview_tests.cc)
target_link_libraries(steep-queue-preview-tests PRIVATE PkgConfig::GLIBMM)
steep_parity_test(preview-regions ../tools/preview_regions_tests.cc)
target_link_libraries(steep-preview-regions-tests PRIVATE PkgConfig::GTKMM)
steep_parity_test(crop-update ../tools/crop_update_state_tests.cc)
steep_parity_test(interactive-refresh ../tools/interactive_refresh_tests.cc ../rtengine/refreshmap.cc)
steep_parity_test(thumbnail-size ../tools/thumbnail_size_snapshot_tests.cc)
steep_parity_test(platform ../tools/platform_tests.cc ../rtengine/memguard.cc)
target_link_libraries(steep-platform-tests PRIVATE PkgConfig::GLIBMM)

get_property(parity_targets DIRECTORY PROPERTY STEEP_PARITY_TARGETS)
add_custom_target(steep-parity-check DEPENDS ${parity_targets})
foreach(target IN LISTS parity_targets)
    add_custom_command(TARGET steep-parity-check POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E echo "Running ${target}"
        COMMAND "${CMAKE_COMMAND}" -E env OMP_NUM_THREADS=1 "$<TARGET_FILE:${target}>"
        VERBATIM)
endforeach()

# Official packages must have the engine features actually linked. A cache
# option alone can't establish that CMake discovered a working runtime.
if(TARGET rtengine)
    get_target_property(steep_links rtengine LINK_LIBRARIES)
    get_target_property(steep_defs rtengine COMPILE_DEFINITIONS)
    if("OpenMP::OpenMP_CXX" IN_LIST steep_links AND "onnxruntime::onnxruntime" IN_LIST steep_links
       AND "RT_AI_MASKING" IN_LIST steep_defs AND "RT_AI_DENOISE" IN_LIST steep_defs
       AND (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" OR WITH_SIMDE))
        add_custom_target(steep-package-check DEPENDS steep-parity-check)
    else()
        add_custom_target(steep-package-check
            COMMAND "${CMAKE_COMMAND}" -E echo "Distribution requires OpenMP, AI masking, AI denoise, and SIMDe on ARM64"
            COMMAND "${CMAKE_COMMAND}" -E false VERBATIM)
    endif()
endif()
