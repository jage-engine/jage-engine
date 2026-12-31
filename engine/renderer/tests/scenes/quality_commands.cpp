#include "jage/core/command_part.hpp"
#include "jage/renderer/quality.hpp"

JAGE_COMMAND("shadow", "renderer",
             "the sun's shadow levels of the quality scenes at each tier (manual 15, \"Shadow levels\"): each level's centre, radius, texel, tile, atlas share and record, the texel by distance from the camera and a still. At a given distance, report the nominal filter width and estimate a projected strut shadow; cost times the shadow pass and the frame with and without shadows on the GPU; cache counts what the sun cache's levels did (drawn, kept, scrolled, moving tiles, casters, texels) still, with a crate moving or with the camera walking, and times it (measure: every tier and case)",
             "levels [--scenes <a,b>] [--tiers <a,b>] [--profile <name>] [--project <dir>] [--set key=value]... [--at <metres> [--strut-mm <width>]] [--size WxH] [--out <dir>] [--json] | cost [--scenes <a,b>] [--tiers <a,b>] [--profile <name>] [--project <dir>] [--set key=value]... [--at <metres> [--strut-mm <width>]] [--size WxH] [--frames N] [--out <dir>] [--json] | cache still [--scene <name>] [--tier low|medium|high] [--size WxH] [--frames N] [--move] [--walk] [--debug-view N] [--out <png>] [--report <json>] | cache cost [--scene <name>] [--tier low|medium|high] [--size WxH] [--frames N] [--move] [--walk] [--report <json>] | cache measure [--scenes <a,b>] [--tiers <a,b>] [--size WxH] [--frames N] [--report <json>]",
             &jage::renderer::shadow_command, None,
             {.values = "scenes tiers profile set at strut-mm size frames scene tier debug-view", .paths = "project out report", .flags = "json move walk"});

static int cmd_matrix(std::span<const std::string_view> args) { return jage::renderer::quality_matrix_command(args.subspan(1)); }

static int cmd_change(std::span<const std::string_view> args) { return jage::renderer::quality_change_command(args.subspan(1)); }

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"quality", "matrix", "--out <dir> [--stills <folder>] [--scenes <a,b>] [--profiles <a,b>] [--tiers <a,b>] [--keys <a,b=state>] [--project <dir>] [--size WxH] [--frames N] [--calibrate] [--require-pass]", &cmd_matrix, {.values = "scenes profiles tiers keys size frames", .paths = "out stills project", .flags = "calibrate require-pass"}});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"quality", "change", "[--scenes <a,b>] [--tiers <start,next,..>] [--set key=value]... [--profile <name>] [--project <dir>] [--size WxH] [--frames N] [--out <dir>] [--require] [--max-rise-mib N] [--max-rise-software-mib N] [--max-overlap-mib N]", &cmd_change, {.values = "max-rise-mib max-rise-software-mib max-overlap-mib", .flags = "require"}});
