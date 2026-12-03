cmake_minimum_required(VERSION 3.22) # 3.22: ENVIRONMENT_MODIFICATION in tests
project(Lune LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

option(LUNE_BUILD_TESTS "Build the automated tests (run them with test.bat or ctest)" ON)
# Where the optional SDKs are unpacked (OIDN, the pipeline libraries): not in git. A worktree can
# point it at the main checkout's.
set(LUNE_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party" CACHE PATH "Folder of the optional third-party SDKs")

find_package(Qt6 REQUIRED COMPONENTS Gui Widgets ShaderTools)
include(cmake/dependencies.cmake)

# ---------------------------------------------------------------------------
# lune_spectral: CIE data and RGB to spectrum uplifting. Plain C++, no Qt, so the
# build-time table generator below can use it.
# ---------------------------------------------------------------------------
add_library(lune_spectral STATIC
    src/engine/spectral/spectral.cpp
    src/engine/spectral/ciedata.cpp
)
target_include_directories(lune_spectral PUBLIC src)

# lune_rgb2spec: optimizes the RGB to spectrum table at build time (a few seconds).
add_executable(lune_rgb2spec tools/rgb2spec.cpp)
target_link_libraries(lune_rgb2spec PRIVATE lune_spectral)
set(LUNE_RGB2SPEC_TABLE "${CMAKE_CURRENT_BINARY_DIR}/spectral/rgb2spec_srgb.bin")
add_custom_command(OUTPUT "${LUNE_RGB2SPEC_TABLE}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/spectral"
    COMMAND lune_rgb2spec 64 "${LUNE_RGB2SPEC_TABLE}"
    DEPENDS lune_rgb2spec
    COMMENT "Optimizing the RGB to spectrum table"
    VERBATIM)
add_custom_target(lune_rgb2spec_table DEPENDS "${LUNE_RGB2SPEC_TABLE}")

# ---------------------------------------------------------------------------
# lune_engine: scene data, file formats and rendering. No Qt Widgets.
# ---------------------------------------------------------------------------
add_library(lune_engine STATIC
    src/engine/scene/scene.cpp
    src/engine/scene/animation.cpp
    src/engine/scene/components.cpp
    src/engine/scene/curve.cpp
    src/engine/scene/primitives.cpp
    src/engine/scene/picking.cpp
    src/engine/material/nodegraph.cpp
    src/engine/material/nodelibrary.cpp
    src/engine/material/materialcompiler.cpp
    src/engine/material/gltfmaterialgraph.cpp
    src/engine/material/particlegraph.cpp
    src/engine/io/objloader.cpp
    src/engine/io/gltfloader.cpp
    src/engine/io/meshimport.cpp
    src/engine/io/hdrimage.cpp
    src/engine/io/sceneio.cpp
    src/engine/io/mitsubaexport.cpp
    src/engine/io/simexport.cpp
    src/engine/io/pipelinelibrary.cpp
    src/engine/io/vdbsequence.cpp
    src/engine/io/alembicsource.cpp
    src/engine/io/imageloader.cpp
    src/engine/render/camera.cpp
    src/engine/render/renderer.cpp
    src/engine/render/texturecache.cpp
    src/engine/render/envdistribution.cpp
    src/engine/render/gpuselect.cpp
    src/engine/render/iblmaps.cpp
    src/engine/render/shadowmaps.cpp
    src/engine/render/imagerender.cpp
    src/engine/render/postprocess.cpp
    src/engine/render/particles.cpp
    src/engine/render/liquids.cpp
    src/engine/render/liquidmesher.cpp
    src/engine/render/liquidsurface.cpp
    src/engine/render/tracealbedo.cpp
    src/engine/render/pathtracer.cpp
    src/engine/render/rtpathtracer.cpp
    src/engine/render/denoiser.cpp
    src/engine/render/photonmap.cpp
    src/engine/render/vkraytracing.cpp
    src/engine/render/fluids.cpp
    src/engine/render/shadernames.cpp
    src/engine/render/shadercache.cpp
    src/engine/render/spectraltables.cpp
    src/engine/render/causticmaps.cpp
    src/engine/render/bvh.cpp
    src/engine/render/meshsdf.cpp
    src/engine/render/rayscene.cpp
)
# Includes are relative to src/: "engine/scene/scene.h", "frontend/core/selection.h"
target_include_directories(lune_engine PUBLIC src)
# QRhi headers (<rhi/qrhi.h>) are semi-public and ship with the GuiPrivate target
# ShaderTools: node materials compile mesh.frag again at runtime (QShaderBaker)
target_link_libraries(lune_engine PUBLIC Qt6::Gui Qt6::GuiPrivate lune_spectral PRIVATE cgltf Qt6::ShaderToolsPrivate)
if(WIN32)
    # dxgi: GpuSelect, the adapters by LUID. d3dcompiler: the runtime shaders' bytecode (shadercache.cpp).
    target_link_libraries(lune_engine PRIVATE dxgi d3dcompiler)
endif()

# ---------------------------------------------------------------------------
# lune_editor_core: editor logic that doesn't need widgets (selection, undo
# commands, gizmo math), so the tests can use it without a UI.
# ---------------------------------------------------------------------------
add_library(lune_editor_core STATIC
    src/frontend/core/selection.cpp
    src/frontend/core/commands.cpp
    src/frontend/core/playback.cpp
    src/frontend/core/displaysettings.cpp
    src/frontend/core/displayhistory.cpp
    src/frontend/core/rendersettings.cpp
    src/frontend/core/batchrender.cpp
    src/frontend/core/appsettings.cpp
    src/frontend/components/viewport/gizmo.cpp
    src/frontend/components/viewport/overlaydraw.cpp
    src/frontend/components/viewport/lighticons.cpp
    src/frontend/components/viewport/curveoverlay.cpp
)
target_link_libraries(lune_editor_core PUBLIC lune_engine)

# ---------------------------------------------------------------------------
# Lune: the editor application
# ---------------------------------------------------------------------------
add_executable(Lune
    src/frontend/components/viewport/viewport.cpp
    src/frontend/components/viewport/statsoverlay.cpp
    src/frontend/components/viewport/displaymenu.cpp
    src/frontend/components/viewport/cameramenu.cpp
    src/frontend/components/viewport/shadingmenu.cpp
    src/frontend/components/render/rendersettingsdialog.cpp
    src/frontend/components/preferences/preferencesdialog.cpp
    src/frontend/components/render/renderresultdialog.cpp
    src/frontend/components/widgets/draglabel.cpp
    src/frontend/components/widgets/keybutton.cpp
    src/frontend/components/widgets/vector3.cpp
    src/frontend/components/panel/panel.cpp
    src/frontend/components/panel/inspector/inspector.cpp
    src/frontend/components/panel/assets/assets.cpp
    src/frontend/components/panel/nodes/nodeeditor.cpp
    src/frontend/components/panel/nodes/nodespanel.cpp
    src/frontend/components/panel/outliner/outliner.cpp
    src/frontend/components/panel/timeline/timeline.cpp
    src/frontend/components/panel/curves/curves.cpp
    src/frontend/components/palette/commandpalette.cpp
    src/frontend/editor.cpp
    src/frontend/frameanimationdriver.cpp
    src/frontend/theme/theme.cpp
    src/frontend/theme/icons.cpp
    src/main.cpp
)
target_link_libraries(Lune PRIVATE lune_editor_core Qt6::Widgets)
# A map of the executable's functions (build/Lune.map): turns the addresses of a crash dump
# into function names, without shipping debug symbols.
if(MSVC)
    target_link_options(Lune PRIVATE /MAP)
endif()

# Shaders: compiled at build time by qsb (Qt Shader Tools) for every QRhi backend,
# embedded as resources at :/shaders/<name>.qsb. They're attached to the executable
# (not to the static engine library) so the resources are always linked in.
qt6_add_shaders(Lune "shaders"
    PREFIX "/shaders"
    BASE "src/engine/render/shaders"
    # GLSL 4.3 / ES 3.1 where the backend is OpenGL: the IBL shaders use bitfieldReverse
    # (GLSL 4.0+), and Qt picks the newest variant the context supports.
    GLSL "310es,430"
    HLSL 50
    PRECOMPILE
    MSL 12
    FILES
        src/engine/render/shaders/fullscreen.vert
        src/engine/render/shaders/fullscreen_flipped.vert
        src/engine/render/shaders/grid.frag
        src/engine/render/shaders/display.frag
        src/engine/render/shaders/downsample.frag
        src/engine/render/shaders/blur.frag
        src/engine/render/shaders/composite.frag
        src/engine/render/shaders/mesh.vert
        src/engine/render/shaders/mesh.frag
        src/engine/render/shaders/outline.vert
        src/engine/render/shaders/outline.frag
        src/engine/render/shaders/overlay.vert
        src/engine/render/shaders/overlay.frag
        src/engine/render/shaders/cube.vert
        src/engine/render/shaders/equirect_to_cube.frag
        src/engine/render/shaders/irradiance.frag
        src/engine/render/shaders/prefilter.frag
        src/engine/render/shaders/brdf_lut.frag
        src/engine/render/shaders/background.vert
        src/engine/render/shaders/background.frag
        src/engine/render/shaders/shadow.vert
        src/engine/render/shaders/shadow.frag
        src/engine/render/shaders/shadow_material.vert
        src/engine/render/shaders/shadow_front.vert
        src/engine/render/shaders/shadow_front.frag
        src/engine/render/shaders/depth_copy.frag
        src/engine/render/shaders/wireframe.vert
        src/engine/render/shaders/wireframe.frag
        src/engine/render/shaders/post_dof.frag
        src/engine/render/shaders/post_dof_composite.frag
        src/engine/render/shaders/post_bloom_down.frag
        src/engine/render/shaders/post_bloom_up.frag
        src/engine/render/shaders/post_bloom_composite.frag
        src/engine/render/shaders/post_chromatic.frag
        src/engine/render/shaders/post_vignette.frag
        src/engine/render/shaders/post_grain.frag
        src/engine/render/shaders/post_fxaa.frag
        src/engine/render/shaders/particle.vert
        src/engine/render/shaders/particle.frag
        src/engine/render/shaders/scene_distance.frag
        src/engine/render/shaders/back_faces.frag
        src/engine/render/shaders/caustic_receiver.frag
        src/engine/render/shaders/caustic_back.frag
        src/engine/render/shaders/caustic_beam.vert
        src/engine/render/shaders/caustic_beam.frag
        src/engine/render/shaders/caustic_resolve.frag
        src/engine/render/shaders/fluid_volume.vert
        src/engine/render/shaders/fluid_volume.frag
        src/engine/render/shaders/fluid_shadow.vert
        src/engine/render/shaders/fluid_shadow.frag
)
# The RGB to spectrum table, made by lune_rgb2spec above: :/spectral/rgb2spec_srgb.bin
# (SpectralTables). Floats don't compress, so it's stored as is.
set_source_files_properties("${LUNE_RGB2SPEC_TABLE}" PROPERTIES GENERATED TRUE)
add_dependencies(Lune lune_rgb2spec_table)
qt_add_resources(Lune "spectral"
    PREFIX "/spectral"
    BASE "${CMAKE_CURRENT_BINARY_DIR}/spectral"
    OPTIONS --no-compress
    FILES "${LUNE_RGB2SPEC_TABLE}"
)

# Compute shaders need GLSL ES 3.1 / GLSL 4.3 where the backend is OpenGL.
set(LUNE_COMPUTE_SHADERS
        src/engine/render/shaders/particles.comp
        src/engine/render/shaders/particle_sort.comp
        src/engine/render/shaders/fluid_clear.comp
        src/engine/render/shaders/fluid_copy.comp
        src/engine/render/shaders/fluid_copy_rest.comp
        src/engine/render/shaders/fluid_rest.comp
        src/engine/render/shaders/fluid_brick_pack.comp
        src/engine/render/shaders/fluid_brick_unpack.comp
        src/engine/render/shaders/fluid_source.comp
        src/engine/render/shaders/fluid_advect.comp
        src/engine/render/shaders/fluid_advect_correct.comp
        src/engine/render/shaders/fluid_forces.comp
        src/engine/render/shaders/fluid_divergence.comp
        src/engine/render/shaders/fluid_pressure.comp
        src/engine/render/shaders/fluid_project.comp
        src/engine/render/shaders/fluid_combustion.comp
        src/engine/render/shaders/fluid_particle_splat.comp
        src/engine/render/shaders/fluid_particle_clear.comp
        src/engine/render/shaders/fluid_particle_resolve.comp
        src/engine/render/shaders/caustic_trace.comp
        src/engine/render/shaders/glass_shadow.comp
        src/engine/render/shaders/glass_shadow_upsample.comp
        src/engine/render/shaders/trace_albedo.comp
        src/engine/render/shaders/path_trace.comp
        src/engine/render/shaders/trace_volume_columns.comp
        src/engine/render/shaders/trace_volume_max.comp
        src/engine/render/shaders/trace_volume_bricks.comp
        src/engine/render/shaders/photon_clear.comp
        src/engine/render/shaders/photon_trace.comp
        src/engine/render/shaders/photon_grid.comp
        src/engine/render/shaders/trace_resolve.frag
        src/engine/render/shaders/liquid_sphere.vert
        src/engine/render/shaders/liquid_depth.frag
        src/engine/render/shaders/liquid_thickness.frag
        src/engine/render/shaders/liquid_smooth.frag
)
qt6_add_shaders(Lune "compute_shaders"
    PREFIX "/shaders"
    BASE "src/engine/render/shaders"
    GLSL "310es,430"
    HLSL 50
    PRECOMPILE
    MSL 12
    FILES
        ${LUNE_COMPUTE_SHADERS}
)

# A compute shader fxc takes longer than qsb's 30 seconds over (path_trace.comp) stays HLSL source
# in its .qsb, and Direct3D 11 would compile it at runtime on every launch: the window frozen for
# half a minute (and closing Lune then seems to hang). cmake/precompile_hlsl.cmake compiles it
# after qsb, with no time limit, and adds the DXBC.
if(WIN32)
    find_program(LUNE_FXC fxc)
    if(NOT LUNE_FXC)
        file(GLOB LUNE_FXC_CANDIDATES "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/fxc.exe")
        if(LUNE_FXC_CANDIDATES)
            list(SORT LUNE_FXC_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
            list(GET LUNE_FXC_CANDIDATES 0 LUNE_FXC)
        endif()
    endif()
    foreach(LUNE_SHADER IN LISTS LUNE_COMPUTE_SHADERS)
        if(LUNE_SHADER MATCHES "[.]comp$")
            get_filename_component(LUNE_SHADER_NAME "${LUNE_SHADER}" NAME)
            add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/.qsb/${LUNE_SHADER_NAME}.qsb" APPEND
                COMMAND "${CMAKE_COMMAND}" "-DQSB=$<TARGET_FILE:Qt6::qsb>" "-DFXC=${LUNE_FXC}"
                        "-DFILE=${CMAKE_CURRENT_BINARY_DIR}/.qsb/${LUNE_SHADER_NAME}.qsb"
                        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/precompile_hlsl.cmake")
        endif()
    endforeach()
endif()

# The traced render on the RT cores (RtPathTracer): path_trace.comp built again with
# GL_EXT_ray_query (raytrace.glsl's LUNE_RAY_QUERY traceGlass), SPIR-V 1.4 from glslangValidator
# (qsb can't translate ray queries), at :/shaders/path_trace_rq.spv. Only where the Vulkan SDK
# is installed; without it the traced render keeps the compute BVH everywhere.
find_package(Vulkan QUIET COMPONENTS glslangValidator)
if(TARGET Vulkan::glslangValidator)
    set(LUNE_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/engine/render/shaders")
    set(LUNE_RQ_DIR "${CMAKE_CURRENT_BINARY_DIR}/rayquery")
    # path_trace.comp and photon_trace.comp (the caustic photons, on the RT cores too).
    set(LUNE_RQ_SPVS "")
    foreach(LUNE_RQ_NAME path_trace photon_trace)
        set(LUNE_RQ_SRC "${LUNE_RQ_DIR}/${LUNE_RQ_NAME}_rq.comp")
        set(LUNE_RQ_SPV "${LUNE_RQ_DIR}/${LUNE_RQ_NAME}_rq.spv")
        add_custom_command(OUTPUT "${LUNE_RQ_SPV}"
            COMMAND ${CMAKE_COMMAND} -DIN=${LUNE_SHADER_DIR}/${LUNE_RQ_NAME}.comp -DOUT=${LUNE_RQ_SRC}
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/rayquery_variant.cmake"
            COMMAND Vulkan::glslangValidator --quiet --target-env vulkan1.2 -V -I${LUNE_SHADER_DIR}
                    "${LUNE_RQ_SRC}" -o "${LUNE_RQ_SPV}"
            DEPENDS ${LUNE_SHADER_DIR}/${LUNE_RQ_NAME}.comp ${LUNE_SHADER_DIR}/raytrace.glsl ${LUNE_SHADER_DIR}/brdf.glsl
                    ${LUNE_SHADER_DIR}/spectral.glsl ${LUNE_SHADER_DIR}/photons.glsl ${LUNE_SHADER_DIR}/dispersion.glsl ${LUNE_SHADER_DIR}/trace_volumes.glsl
                    ${LUNE_SHADER_DIR}/fluid_noise.glsl ${LUNE_SHADER_DIR}/fluid_fire.glsl
                    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rayquery_variant.cmake
            COMMENT "Compiling ${LUNE_RQ_NAME}.comp for ray queries (${LUNE_RQ_NAME}_rq.spv)"
            VERBATIM)
        set_source_files_properties("${LUNE_RQ_SPV}" PROPERTIES GENERATED TRUE)
        list(APPEND LUNE_RQ_SPVS "${LUNE_RQ_SPV}")
    endforeach()
    qt_add_resources(Lune "rayquery_shaders"
        PREFIX "/shaders"
        BASE "${LUNE_RQ_DIR}"
        OPTIONS --no-compress
        FILES ${LUNE_RQ_SPVS})

    # VK_LAYER_LUNE_ray_tracing (src/vklayer): turns on ray queries in the Vulkan device Qt
    # creates for the viewport, which QRhi can't be asked to do. Next to Lune.exe with its
    # manifest; Lune enables it for its own process (VkRayTracing::enableViewportLayer).
    add_library(lune_vk_layer SHARED src/vklayer/lune_vk_layer.cpp)
    target_link_libraries(lune_vk_layer PRIVATE Vulkan::Headers)
    set_target_properties(lune_vk_layer PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:Lune>"
                                                   LIBRARY_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:Lune>")
    # Lune.exe's folder (single-configuration generator: the build folder).
    configure_file(src/vklayer/VK_LAYER_LUNE_ray_tracing.json.in
                   "${CMAKE_CURRENT_BINARY_DIR}/VK_LAYER_LUNE_ray_tracing.json" @ONLY)
    add_dependencies(Lune lune_vk_layer)
else()
    message(STATUS "No Vulkan SDK (glslangValidator): the traced render won't use the RT cores")
endif()

# Intel Open Image Denoise (the traced render's denoiser, engine/render/denoiser.*): its headers
# from third_party/oidn-<version> (unpacked there, not in git), its DLLs copied next to Lune.exe
# and loaded at run time. Without the folder, Lune builds without the denoiser.
file(GLOB LUNE_OIDN_DIRS LIST_DIRECTORIES true "${LUNE_THIRD_PARTY_DIR}/oidn-*")
if(LUNE_OIDN_DIRS)
    list(SORT LUNE_OIDN_DIRS)
    list(GET LUNE_OIDN_DIRS -1 LUNE_OIDN_DIR) # the newest
    target_include_directories(lune_engine PRIVATE "${LUNE_OIDN_DIR}/include")
    # The core, the CPU device (with TBB) and the CUDA one; OIDN skips devices it can't load.
    set(LUNE_OIDN_DLLS OpenImageDenoise.dll OpenImageDenoise_core.dll OpenImageDenoise_device_cpu.dll
                       OpenImageDenoise_device_cuda.dll tbb12.dll)
    foreach(dll IN LISTS LUNE_OIDN_DLLS)
        add_custom_command(TARGET Lune POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LUNE_OIDN_DIR}/bin/${dll}" "$<TARGET_FILE_DIR:Lune>"
            VERBATIM)
    endforeach()
    message(STATUS "Open Image Denoise: ${LUNE_OIDN_DIR}")
else()
    message(STATUS "No Open Image Denoise in third_party/: the traced render won't be denoised")
endif()

# lune_pipeline: OpenVDB and Alembic behind a C interface (src/pipeline/lunepipeline.h), a DLL
# Lune loads at run time (engine/io/simexport.*) for the simulation export. The libraries come
# from vcpkg, installed into third_party/vcpkg-pipeline (not in git; docs/rendering.md,
# "Simulation export"). Without them Lune builds without the DLL and the export says why.
# The DLL and every library it needs go into pipeline/ next to Lune.exe.
set(LUNE_PIPELINE_PREFIX "${LUNE_THIRD_PARTY_DIR}/vcpkg-pipeline/x64-windows")
if(EXISTS "${LUNE_PIPELINE_PREFIX}/share/openvdb" AND EXISTS "${LUNE_PIPELINE_PREFIX}/share/alembic")
    list(APPEND CMAKE_PREFIX_PATH "${LUNE_PIPELINE_PREFIX}")
    # OpenVDB installs a find module (what vcpkg's toolchain wrapper would use), Alembic a
    # package config.
    set(LUNE_PREV_MODULE_PATH ${CMAKE_MODULE_PATH})
    list(APPEND CMAKE_MODULE_PATH "${LUNE_PIPELINE_PREFIX}/share/openvdb")
    set(OPENVDB_USE_STATIC_LIBS OFF)
    find_package(OpenVDB MODULE)
    set(CMAKE_MODULE_PATH ${LUNE_PREV_MODULE_PATH})
    find_package(Alembic CONFIG)
endif()
if(OpenVDB_FOUND AND Alembic_FOUND)
    add_library(lune_pipeline SHARED src/pipeline/lunepipeline.cpp)
    target_link_libraries(lune_pipeline PRIVATE OpenVDB::openvdb Alembic::Alembic)
    target_compile_definitions(lune_pipeline PRIVATE NOMINMAX _USE_MATH_DEFINES)
    if(MSVC)
        target_compile_options(lune_pipeline PRIVATE /bigobj /EHsc)
    endif()
    set_target_properties(lune_pipeline PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/pipeline"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/pipeline")
    file(GLOB LUNE_PIPELINE_DLLS "${LUNE_PIPELINE_PREFIX}/bin/*.dll")
    list(FILTER LUNE_PIPELINE_DLLS EXCLUDE REGEX "tbbmalloc_proxy") # replaces malloc when loaded: not wanted
    # OIDN ships its own (newer) tbb12.dll next to Lune.exe: one TBB in the process, that one
    # (the DLL's dependencies are looked for in pipeline/, then in the application's folder).
    if(LUNE_OIDN_DIR)
        list(FILTER LUNE_PIPELINE_DLLS EXCLUDE REGEX "/tbb12\.dll$")
    endif()
    add_custom_command(TARGET lune_pipeline POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${LUNE_PIPELINE_DLLS} "$<TARGET_FILE_DIR:lune_pipeline>"
        VERBATIM)
    add_dependencies(Lune lune_pipeline)
    message(STATUS "Simulation export (OpenVDB ${OpenVDB_VERSION}, Alembic ${Alembic_VERSION}): ${LUNE_PIPELINE_PREFIX}")
    if(OpenVDB_VERSION VERSION_LESS 13)
        message(WARNING "OpenVDB ${OpenVDB_VERSION} can't read the half grids of newer files (Houdini 21): install 13 "
                        "with the overlay in cmake/vcpkg-ports (docs/rendering.md, Simulation export)")
    endif()
else()
    message(STATUS "No OpenVDB / Alembic in third_party/vcpkg-pipeline: no simulation export")
endif()

if(WIN32)
    find_program(WINDEPLOYQT windeployqt
        HINTS "${Qt6_DIR}/../../../bin")
    if(WINDEPLOYQT)
        add_custom_command(TARGET Lune POST_BUILD
            COMMAND "${WINDEPLOYQT}" --no-translations --no-opengl-sw
                    --no-system-d3d-compiler "$<TARGET_FILE:Lune>")
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(LUNE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# The application's icon (assets/app.ico, from assets/icons/app.svg by tools/make_app_icon.py):
# the windows' through Qt's resources (main.cpp), Lune.exe's through a Windows resource.
qt6_add_resources(Lune "appicon"
    PREFIX "/"
    BASE "assets"
    FILES assets/app.ico
)
if(WIN32)
    target_sources(Lune PRIVATE assets/app.rc)
endif()

# Interface icons (assets/icons/*.svg, white on transparent), at :/icons/<name>.svg; the
# editor tints them with the theme's colors (frontend/theme/icons.h).
file(GLOB LUNE_ICONS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/*.svg")
qt6_add_resources(Lune "icons"
    PREFIX "/icons"
    BASE "assets/icons"
    FILES ${LUNE_ICONS}
)

# GLSL sources needed at runtime: node materials put generated code into mesh.frag and
# compile it again (and, for their shadows, into shadow_material.glsl); the node types are
# read from material_nodes.glsl. Particle graphs do the same with particles.comp and
# particle_nodes.glsl. On OpenGL, fluid volumes rebuild fluid_volume.frag without dual-source
# outputs (FluidSystem::createPipelines).
qt6_add_resources(Lune "shadersrc"
    PREFIX "/shadersrc"
    BASE "src/engine/render/shaders"
    FILES
        src/engine/render/shaders/mesh.frag
        src/engine/render/shaders/spectral.glsl
        src/engine/render/shaders/refraction.glsl
        src/engine/render/shaders/dispersion.glsl
        src/engine/render/shaders/brdf.glsl
        src/engine/render/shaders/liquid.glsl
        src/engine/render/shaders/liquid_material.glsl
        src/engine/render/shaders/material_nodes.glsl
        src/engine/render/shaders/shadow_material.glsl
        src/engine/render/shaders/caustic_material.glsl
        src/engine/render/shaders/particles.comp
        src/engine/render/shaders/particle_nodes.glsl
        src/engine/render/shaders/fluid_volume.frag
        src/engine/render/shaders/fluid_noise.glsl
        src/engine/render/shaders/fluid_fire.glsl
)
