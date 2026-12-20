cmake_minimum_required(VERSION 3.20)
project(shadowkey_render_autotest LANGUAGES CXX C)
find_package(Threads REQUIRED)
option(SK_RENDER_AUTOTEST_SPHERICAL_VISIBILITY "Exercise Vita spherical model visibility in GPU frames" OFF)
set(PORT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_executable(shadowkey_render_autotest
    main.cpp
    "${PORT}/src/assets/zone_file.cpp"
    "${PORT}/src/render3d/zone_renderer.cpp"
    "${PORT}/src/world/automap.cpp"
    "${PORT}/src/world/entity_types.cpp"
    "${PORT}/src/world/model_archive.cpp"
    "${PORT}/src/world/model_collision.cpp"
    "${PORT}/src/world/zone.cpp"
    "${PORT}/third_party/puff/puff.c")
target_compile_features(shadowkey_render_autotest PRIVATE cxx_std_17)
target_include_directories(shadowkey_render_autotest PRIVATE "${PORT}/src" "${PORT}/third_party/puff")
target_link_libraries(shadowkey_render_autotest PRIVATE Threads::Threads)
if(SK_RENDER_AUTOTEST_SPHERICAL_VISIBILITY)
  target_compile_definitions(shadowkey_render_autotest PRIVATE SK_VITA_GXM_OPAQUE_MODELS)
endif()
