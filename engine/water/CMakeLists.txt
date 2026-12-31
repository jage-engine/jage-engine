# jage::water - the FFT ocean's sea state, spectrum and deterministic sampler, lakes and rivers, buoyancy in the physics step (manual
# chapter 37), in every profile. jage::water_render draws the ocean per quality tier and the Water material through every renderer.
add_library(jage_water STATIC src/bank.cpp src/bank_asset.cpp src/bank_stone.cpp src/bank_rule.cpp src/ocean.cpp src/lake.cpp src/water.cpp src/water_commands.cpp src/abi_water.cpp src/wake.cpp src/flow.cpp src/flow_asset.cpp src/fall.cpp src/river_current.cpp src/exposure.cpp src/dry.cpp src/dry_field.cpp src/hull.cpp src/dry_assets.cpp src/dry_probe.cpp src/surf.cpp src/surf_probe.cpp)
add_library(jage::water ALIAS jage_water)
target_include_directories(jage_water PUBLIC include)
target_link_libraries(jage_water PUBLIC jage::core jage::schema jage::ecs jage::sim jage::scene jage::spline jage::jobs jage::weather PRIVATE jage::terrain jage::platform jage::physics jage::csg jage::assets jage::scripting jage::streaming)
jage_apply_warnings(jage_water)
jage_third_party_notice(NAME GodotOceanWaves VERSION a171446f8174 LICENSE MIT URL https://github.com/2Retr0/GodotOceanWaves
    USE "every build: the ocean's sea state and spectrum (ocean.cpp, written after this project)"
    FILES "${JAGE_ROOT}/docs/licensing/third-party/GodotOceanWaves-LICENSE.txt")
# the renderer glue: the cascades, the ocean grid, the water material's draws, the depth pre-pass (not in the server profile)
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_water_render STATIC src/bank_render.cpp src/render.cpp src/fall_render.cpp src/fall_rock.cpp src/spray_book.cpp src/wake_render.cpp src/lake_patch.cpp src/shore_foam.cpp src/ripple_tile.cpp src/ripple_map.cpp)
    add_library(jage::water_render ALIAS jage_water_render)
    target_link_libraries(jage_water_render PUBLIC jage::water PRIVATE jage::streaming jage::terrain_render jage::vegetation_render jage::renderer jage::rhi jage::rendergraph jage::shaders jage::platform jage::assets jage::physics jage::csg jage::csg_render jage::spline jage::spline_render jage::weather jage::weather_render)
    jage_apply_warnings(jage_water_render)
    jage_fp_class(jage_water_render RELAXED)
endif()
