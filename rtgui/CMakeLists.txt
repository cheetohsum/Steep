# Common source files for both CLI and non-CLI execautables
set(CLISOURCEFILES
    alignedmalloc.cc
    editbench-cli.cc
    editcallbacks.cc
    main-cli.cc
    multilangmgr.cc
    options.cc
    paramsedited.cc
    pathutils.cc
    threadutils.cc
)

set(RT_GUI_TOOL_PANEL_SOURCES
    tools/bayerpreprocess.cc
    tools/bayerprocess.cc
    tools/bayerrawexposure.cc
    tools/blackwhite.cc
    tools/cacorrection.cc
    tools/chmixer.cc
    tools/colorappearance.cc
    tools/colorgrading.cc
    tools/colortoning.cc
    tools/compressgamut.cc
    tools/crop.cc
    tools/darkframe.cc
    tools/defringe.cc
    tools/dehaze.cc
    tools/dirpyrdenoise.cc
    tools/doubleexposure.cc
    tools/dirpyrequalizer.cc
    tools/distortion.cc
    tools/epd.cc
    tools/fattaltonemap.cc
    tools/filmnegative.cc
    tools/filmpresets.cc
    tools/filmsimulation.cc
    tools/flatfield.cc
    tools/framing.cc
    tools/gradient.cc
    tools/hsvequalizer.cc
    tools/icmpanel.cc
    tools/pointcolor.cc
    tools/aidenoise.cc
    tools/impulsedenoise.cc
    tools/labcurve.cc
    tools/lensgeom.cc
    tools/lensprofile.cc
    tools/localcontrast.cc
    tools/texture.cc
    tools/clarity.cc
    tools/grain.cc
    tools/lighteffects.cc
    tools/lensblur.cc
    tools/locallab.cc
    tools/locallabtools.cc
    tools/locallabtools2.cc
    tools/locallabaimask.cc
    tools/pcvignette.cc
    tools/pdsharpening.cc
    tools/perspective.cc
    tools/preprocess.cc
    tools/preprocesswb.cc
    tools/prsharpening.cc
    tools/rawcacorrection.cc
    tools/rawexposure.cc
    tools/resize.cc
    tools/retinex.cc
    tools/rgbcurves.cc
    tools/rotate.cc
    tools/sensorbayer.cc
    tools/sensorxtrans.cc
    tools/shadowshighlights.cc
    tools/sharpenedge.cc
    tools/sharpening.cc
    tools/sharpenmicro.cc
    tools/softlight.cc
    tools/spot.cc
    tools/tonecurve.cc
    tools/toneequalizer.cc
    tools/vibrance.cc
    tools/vignetting.cc
    tools/wavelet.cc
    tools/whitebalance.cc
    tools/xtransprocess.cc
    tools/xtransrawexposure.cc
)

set(RT_GUI_WIDGET_SOURCES
    # Basic
    widgets/basic/adjuster.cc
    widgets/basic/checkbox.cc
    widgets/basic/coloredbar.cc
    widgets/basic/colorpreview.cc
    widgets/basic/colorwheel.cc
    widgets/basic/coordinateadjuster.cc
    widgets/basic/lwbutton.cc
    widgets/basic/lwbuttonset.cc
    widgets/basic/popupbutton.cc
    widgets/basic/popupcommon.cc
    widgets/basic/popuptogglebutton.cc
    widgets/basic/shcselector.cc
    widgets/basic/thresholdadjuster.cc
    widgets/basic/thresholdselector.cc
    # Curves
    widgets/curves/curveeditor.cc
    widgets/curves/curveeditorgroup.cc
    widgets/curves/diagonalcurveeditorsubgroup.cc
    widgets/curves/flatcurveeditorsubgroup.cc
    widgets/curves/mycurve.cc
    widgets/curves/mydiagonalcurve.cc
    widgets/curves/myflatcurve.cc
)

set(RT_GUI_WINDOWS_SOURCES
    windows/doubleexposuredlg.cc
    windows/maskpaintdlg.cc
    windows/editwindow.cc
    windows/historydialog.cc
    windows/iccprofilecreator.cc
    windows/navigatordialog.cc
    windows/partialpastedlg.cc
    windows/preferences.cc
    windows/renamedlg.cc
    windows/rtappchooserdialog.cc
    windows/rtwindow.cc
    windows/saveasdlg.cc
    windows/splash.cc
)

set(RT_GUI_MCP_SOURCES
    mcp/mcpprotocol.cc
    mcp/mcpserver.cc
    mcp/mcptools.cc
    mcp/mcpresources.cc
    mcp/mcpdialog.cc
    mcp/mcpvolumewatcher.cc
)

set(NONCLISOURCEFILES
    albumbrowser.cc
    dircleanupcore.cc
    dircleanupwindow.cc
    alignedmalloc.cc
    aspectratios.cc
    autoedit.cc
    autolookpreview.cc
    panelshot.cc
    backgroundtasks.cc
    batchqueue.cc
    batchqueuebuttonset.cc
    batchqueueentry.cc
    batchqueuepanel.cc
    batchtoolpanelcoord.cc
    bqentryupdater.cc
    browserfilter.cc
    phototags.cc
    phototagwidgets.cc
    cacheimagedata.cc
    cachemanager.cc
    clipboard.cc
    coarsepanel.cc
    controllines.cc
    aimaskthumb.cc
    controlspotpanel.cc
    crophandler.cc
    cropwindow.cc
    cursormanager.cc
    dirbrowser.cc
    dynamicprofilepanel.cc
    editbuffer.cc
    editcallbacks.cc
    editorpanel.cc
    editwidgets.cc
    exposurepreviewstrip.cc
    eventmapper.cc
    exiffiltersettings.cc
    exifpanel.cc
    exportpanel.cc
    externaleditorpreferences.cc
    extprog.cc
    filebrowser.cc
    filebrowserentry.cc
    filecatalog.cc
    filepanel.cc
    filethumbnailbuttonset.cc
    filterpanel.cc
    guiutils.cc
    motion.cc
    imagescanhelpers.cc
    selectsindex.cc
    hidpi.cc
    histogrampanel.cc
    history.cc
    imagearea.cc
    imageareapanel.cc
    indclippedpanel.cc
    inspector.cc
    iptcpanel.cc
    labgrid.cc
    lockablecolorpicker.cc
    main.cc
    metadatapanel.cc
    modebuttonbar.cc
    multilangmgr.cc
    navigator.cc
    options.cc
    paramsedited.cc
    pathutils.cc
    placesbrowser.cc
    previewhandler.cc
    previewloader.cc
    previewmodepanel.cc
    previewwindow.cc
    presetlistpanel.cc
    profilepanel.cc
    profilestorecombobox.cc
    recentbrowser.cc
    rtimage.cc
    rtscalable.cc
    rtsurface.cc
    saveformatpanel.cc
    watermarkpanel.cc
    watermarkrenderer.cc
    smartmaskbar.cc
    modeldownloader.cc
    soundman.cc
    steeppopup.cc
    gradingpresets.cc
    gradingpresetmenu.cc
    steepperflog.cc
    threadutils.cc
    thumbbrowserbase.cc
    thumbbrowserentrybase.cc
    thumbimageupdater.cc
    thumbnail.cc
    toolbar.cc
    toollocationpref.cc
    toolpanel.cc
    toolpanelcoord.cc
    zoompanel.cc
    ${RT_GUI_TOOL_PANEL_SOURCES}
    ${RT_GUI_WIDGET_SOURCES}
    ${RT_GUI_WINDOWS_SOURCES}
    ${RT_GUI_MCP_SOURCES}
)

if(APPLE)
    find_package(MacIntegration REQUIRED)
    # At the time of writing CMake has no module finder for gtkmacintegration so here we have it hard-coded, if installed via macports it should be in /opt/local/...
    set(EXTRA_LIB_RTGUI "${MacIntegration_LIBRARIES}")
    set(EXTRA_INCDIR "${EXTRA_INCDIR}" "${MacIntegration_INCLUDE_DIRS}")
endif()

if(WIN32)
    set(EXTRA_SRC_CLI myicon.rc)
    set(EXTRA_SRC_NONCLI myicon.rc)
    set(EXTRA_LIB_RTGUI winmm)
endif()

# Create new executables targets
add_executable(rth "${EXTRA_SRC_NONCLI}" "${NONCLISOURCEFILES}")
add_executable(rth-cli "${EXTRA_SRC_CLI}" "${CLISOURCEFILES}")

# Subdirectories that are not libraries themselves should be included
# like #include "your_subdirectory/header.h"
target_include_directories(rth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(rth-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Add dependencies to executables targets
add_dependencies(rth UpdateInfo)
add_dependencies(rth-cli UpdateInfo)

# Create config.h which defines where data are stored
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/config.h.in" "${CMAKE_CURRENT_BINARY_DIR}/config.h")
# UpdateInfo and above creates new headers in build directory
target_include_directories(rth BEFORE PRIVATE ${CMAKE_BINARY_DIR}/rtgui)
target_include_directories(rth-cli BEFORE PRIVATE ${CMAKE_BINARY_DIR}/rtgui)

rt_setup_target(rth)
rt_setup_target(rth-cli)

#Define a target specific definition to use in code
target_compile_definitions(rth PUBLIC GUIVERSION)
# Where the Remove Object model can be fetched from, if anywhere. Empty means
# the download offer is not shown and the model has to arrive with the build.
target_compile_definitions(rth PRIVATE
    "STEEP_INPAINT_MODEL_URL=\"${AI_INPAINT_MODEL_URL}\""
    "STEEP_INPAINT_MODEL_SHA256=\"${AI_INPAINT_MODEL_SHA256}\"")
target_compile_definitions(rth-cli PUBLIC CLIVERSION)

# Set executables targets properties, i.e. output filename and compile flags
# for "Debug" builds, open a console in all cases for Windows version
if((WIN32) AND NOT (CMAKE_BUILD_TYPE STREQUAL "Debug"))
    set_target_properties(rth PROPERTIES LINK_FLAGS "-mwindows")
endif()
set_target_properties(rth PROPERTIES OUTPUT_NAME steep)
set_target_properties(rth-cli PROPERTIES OUTPUT_NAME steep-cli)

if(WIN32 AND WITH_AI_MASKING)
    set(AI_MASK_MODEL
        "${PROJECT_SOURCE_DIR}/rtdata/models/ade20k_mobilenetv2_c1.onnx")
    set(AI_INPAINT_MODEL
        "${PROJECT_SOURCE_DIR}/rtdata/models/lama_inpainting.onnx")
    set(AI_SUBJECT_MODEL
        "${PROJECT_SOURCE_DIR}/rtdata/models/u2net_subject.onnx")
    add_custom_command(
        TARGET rth POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:rth>/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${AI_MASK_MODEL}"
            "$<TARGET_FILE_DIR:rth>/models/ade20k_mobilenetv2_c1.onnx"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${BUNDLE_BASE_INSTALL_DIR}/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${AI_MASK_MODEL}"
            "${BUNDLE_BASE_INSTALL_DIR}/models/ade20k_mobilenetv2_c1.onnx"
        COMMENT "Bundling the AI masking model"
    )
    if(EXISTS "${AI_INPAINT_MODEL}")
        add_custom_command(
            TARGET rth POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${AI_INPAINT_MODEL}"
                "$<TARGET_FILE_DIR:rth>/models/lama_inpainting.onnx"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${AI_INPAINT_MODEL}"
                "${BUNDLE_BASE_INSTALL_DIR}/models/lama_inpainting.onnx"
            COMMENT "Bundling the AI inpainting model"
        )
    endif()
    if(EXISTS "${AI_SUBJECT_MODEL}")
        add_custom_command(
            TARGET rth POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${AI_SUBJECT_MODEL}"
                "$<TARGET_FILE_DIR:rth>/models/u2net_subject.onnx"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${AI_SUBJECT_MODEL}"
                "${BUNDLE_BASE_INSTALL_DIR}/models/u2net_subject.onnx"
            COMMENT "Bundling the AI subject model"
        )
    endif()
    # Upgraded models (rtdata/models/README.md). Over GitHub's 100 MiB limit,
    # so gitignored and exported locally with tools/export_*_model.py; the
    # engine prefers them when present and falls back to the two above.
    foreach(AI_EXTRA_MODEL ade20k_hrnetv2_c1.onnx birefnet_subject.onnx)
        if(EXISTS "${PROJECT_SOURCE_DIR}/rtdata/models/${AI_EXTRA_MODEL}")
            add_custom_command(
                TARGET rth POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${PROJECT_SOURCE_DIR}/rtdata/models/${AI_EXTRA_MODEL}"
                    "$<TARGET_FILE_DIR:rth>/models/${AI_EXTRA_MODEL}"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${PROJECT_SOURCE_DIR}/rtdata/models/${AI_EXTRA_MODEL}"
                    "${BUNDLE_BASE_INSTALL_DIR}/models/${AI_EXTRA_MODEL}"
                COMMENT "Bundling ${AI_EXTRA_MODEL}"
            )
        endif()
    endforeach()
endif()

target_include_directories(rth PRIVATE ${EXTRA_INCDIR})
target_include_directories(rth-cli PRIVATE ${EXTRA_INCDIR})

target_link_directories(rth PRIVATE ${EXTRA_LIBDIR})
target_link_directories(rth-cli PRIVATE ${EXTRA_LIBDIR})

# Add linked libraries dependencies to executables targets
target_link_libraries(rth PRIVATE
    rtengine
    PkgConfig::GTKMM
    ${EXTRA_LIB_RTGUI}
)
target_link_libraries(rth-cli PRIVATE
    rtengine
    PkgConfig::GTKMM
    ${EXTRA_LIB_RTGUI}
)

option(STEEP_BUILD_PROFILE_TESTS "Build native film recipe regression tests" OFF)
include("${PROJECT_SOURCE_DIR}/cmake/SteepParity.cmake")

if(STEEP_BUILD_PROFILE_TESTS)
    add_executable(steep-crop-frame-tests ../tools/crop_frame_scale_tests.cc)
    target_include_directories(steep-crop-frame-tests PRIVATE ${PROJECT_SOURCE_DIR})
    target_link_libraries(steep-crop-frame-tests PRIVATE PkgConfig::GTKMM)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(steep-crop-frame-tests PRIVATE OpenMP::OpenMP_CXX)
    endif()
    add_executable(steep-export-file-tests ../tools/exportfile_tests.cc)
    target_include_directories(steep-export-file-tests PRIVATE ${PROJECT_SOURCE_DIR})
    target_link_libraries(steep-export-file-tests PRIVATE PkgConfig::GLIBMM)
    add_executable(steep-dircleanup-tests ../tools/dircleanup_tests.cc dircleanupcore.cc)
    target_include_directories(steep-dircleanup-tests PRIVATE ${PROJECT_SOURCE_DIR})
    target_link_libraries(steep-dircleanup-tests PRIVATE PkgConfig::GLIBMM)
    add_executable(steep-gradient-geometry-tests ../tools/gradient_geometry_tests.cc)
    target_include_directories(steep-gradient-geometry-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(steep-stuck-pixel-tests ../tools/stuck_pixel_tests.cc)
    add_executable(steep-stuck-pixel-memory-tests ../tools/stuck_pixel_memory_tests.cc ../rtengine/stuckpixelmemory.cc)
    target_link_libraries(steep-stuck-pixel-memory-tests PRIVATE PkgConfig::GTKMM)
    # Offline halation kernel tracer; --check-tables fails if the committed
    # rtengine/filmhalationtables.cc no longer matches the tracer.
    add_executable(steep-halation-tracer ../tools/halation_tracer.cc ../rtengine/filmhalationtables.cc)
    target_compile_definitions(steep-halation-tracer PRIVATE HALATION_TABLES_LINKED)
    find_package(OpenMP)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(steep-halation-tracer PRIVATE OpenMP::OpenMP_CXX)
    endif()
    add_executable(steep-halation-convolve-tests ../tools/halation_convolve_tests.cc
        ../rtengine/filmhalation.cc ../rtengine/filmhalationtables.cc threadutils.cc)
    target_include_directories(steep-halation-convolve-tests PRIVATE ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(steep-halation-convolve-tests PRIVATE PkgConfig::FFTW3F PkgConfig::GTKMM)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(steep-halation-convolve-tests PRIVATE OpenMP::OpenMP_CXX)
    endif()
    add_executable(steep-histogram-style-tests ../tools/histogram_style_tests.cc)
    target_include_directories(steep-histogram-style-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(steep-histogram-style-tests PRIVATE PkgConfig::GTKMM)
    set(PROFILE_TEST_SOURCES ${CLISOURCEFILES})
    list(REMOVE_ITEM PROFILE_TEST_SOURCES main-cli.cc)
    add_executable(steep-de-motion-tests ../tools/double_exposure_motion_tests.cc ${PROFILE_TEST_SOURCES})
    add_dependencies(steep-de-motion-tests UpdateInfo)
    target_include_directories(steep-de-motion-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/rtgui ${EXTRA_INCDIR})
    target_link_directories(steep-de-motion-tests PRIVATE ${EXTRA_LIBDIR})
    target_compile_definitions(steep-de-motion-tests PRIVATE CLIVERSION)
    rt_setup_target(steep-de-motion-tests)
    target_link_libraries(steep-de-motion-tests PRIVATE rtengine PkgConfig::GTKMM ${EXTRA_LIB_RTGUI})

    add_executable(steep-profile-tests ../tools/film_look_tests.cc ${PROFILE_TEST_SOURCES})
    add_dependencies(steep-profile-tests UpdateInfo)
    target_include_directories(steep-profile-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/rtgui ${EXTRA_INCDIR})
    target_link_directories(steep-profile-tests PRIVATE ${EXTRA_LIBDIR})
    target_compile_definitions(steep-profile-tests PRIVATE CLIVERSION)
    rt_setup_target(steep-profile-tests)
    target_link_libraries(steep-profile-tests PRIVATE rtengine PkgConfig::GTKMM ${EXTRA_LIB_RTGUI})
    add_executable(steep-grading-tests ../tools/grading_preset_tests.cc gradingpresets.cc ${PROFILE_TEST_SOURCES})
    add_dependencies(steep-grading-tests UpdateInfo)
    target_include_directories(steep-grading-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/rtgui ${EXTRA_INCDIR})
    target_link_directories(steep-grading-tests PRIVATE ${EXTRA_LIBDIR})
    target_compile_definitions(steep-grading-tests PRIVATE CLIVERSION)
    rt_setup_target(steep-grading-tests)
    target_link_libraries(steep-grading-tests PRIVATE rtengine PkgConfig::GTKMM ${EXTRA_LIB_RTGUI})

    add_executable(steep-watermark-tests ../tools/watermark_tests.cc watermarkrenderer.cc ${PROFILE_TEST_SOURCES})
    add_dependencies(steep-watermark-tests UpdateInfo)
    target_include_directories(steep-watermark-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/rtgui ${EXTRA_INCDIR})
    target_link_directories(steep-watermark-tests PRIVATE ${EXTRA_LIBDIR})
    target_compile_definitions(steep-watermark-tests PRIVATE CLIVERSION)
    rt_setup_target(steep-watermark-tests)
    target_link_libraries(steep-watermark-tests PRIVATE rtengine PkgConfig::GTKMM ${EXTRA_LIB_RTGUI})
endif()

if(TCMALLOC_FOUND)
    target_link_libraries(rth PRIVATE TCMALLOC::TCMALLOC)
    target_link_libraries(rth-cli PRIVATE TCMALLOC::TCMALLOC)
endif()
if(USE_LIBCANBERRA)
    target_link_libraries(rth PRIVATE PkgConfig::CANBERRA)
endif()

# Install executables
install(TARGETS rth DESTINATION "${BINDIR}")
install(TARGETS rth-cli DESTINATION "${BINDIR}")
