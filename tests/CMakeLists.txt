# Automated tests (Qt Test). Each tst_*.cpp is one executable and one CTest test.
# Run them all with test.bat, or: ctest --test-dir build --output-on-failure

find_package(Qt6 REQUIRED COMPONENTS Test)

# Qt DLLs aren't deployed next to the test executables: put Qt's bin folder on PATH.
set(LUNE_QT_BIN "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_BINS}")

function(lune_add_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE lune_editor_core Qt6::Test)
    target_compile_definitions(${name} PRIVATE LUNE_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${LUNE_QT_BIN}"
        TIMEOUT 60)
endfunction()

lune_add_test(tst_scene)
lune_add_test(tst_commands)
lune_add_test(tst_sceneio)
lune_add_test(tst_meshimport)
lune_add_test(tst_picking)
lune_add_test(tst_gizmo)
lune_add_test(tst_displaysettings)
lune_add_test(tst_displayhistory)
lune_add_test(tst_lighticons)
lune_add_test(tst_hdrimage)
lune_add_test(tst_camera)
lune_add_test(tst_material)
lune_add_test(tst_rendersettings)
lune_add_test(tst_animation)
lune_add_test(tst_particlegraph)
lune_add_test(tst_spectral)
lune_add_test(tst_mitsubaexport)
lune_add_test(tst_bvh)
lune_add_test(tst_meshsdf)
lune_add_test(tst_curve)
lune_add_test(tst_vdbsequence)
lune_add_test(tst_alembicsource)
target_link_libraries(tst_material PRIVATE Qt6::ShaderToolsPrivate) # compiles generated shaders
target_link_libraries(tst_particlegraph PRIVATE Qt6::ShaderToolsPrivate)
# The table the build embeds in Lune, checked as it is.
add_dependencies(tst_spectral lune_rgb2spec_table)
target_compile_definitions(tst_spectral PRIVATE LUNE_RGB2SPEC_TABLE="${LUNE_RGB2SPEC_TABLE}")
