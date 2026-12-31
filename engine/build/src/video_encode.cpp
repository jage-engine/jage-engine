#include "video_encode.hpp"
#include "jage/platform/process.hpp"
#include <algorithm>
#include <vector>

namespace jage::build {
bool encode_movie(std::string_view target, std::string& source, jage::platform::ScopedTempDir& folder, std::size_t index, std::string& error) {
    using namespace jage;
    std::string ext(platform::extension(source));
    for (char& c : ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (target != "linux" || (ext != ".webm" && ext != ".mp4" && ext != ".mov" && ext != ".m4v")) return true;
    if (!folder.create()) { error = "cannot create movie staging folder"; return false; }
    const auto out = folder.child(std::to_string(index) + ".mp4");
    std::string tool;
    if (!platform::get_env("JAGE_FFMPEG", tool) || tool.empty()) tool = "ffmpeg";
    std::vector<std::string_view> args{"-nostdin", "-loglevel", "error", "-protocol_whitelist", "file",
        "-f", ext == ".webm" ? "matroska" : "mov", "-threads", "1", "-i", source, "-map", "0:v:0", "-map", "0:a:0?",
        "-map_metadata", "-1", "-map_chapters", "-1", "-fflags", "+bitexact", "-flags:v", "+bitexact", "-flags:a", "+bitexact",
        "-threads", "1", "-pix_fmt", "yuv420p", "-g", "30", "-ar", "48000", "-ac", "2",
        "-c:v", "libaom-av1", "-cpu-used", "6", "-row-mt", "0", "-lag-in-frames", "0", "-c:a", "libopus", out};
    platform::ProcessResult result;
    if (!platform::run_tied(platform::ProgramClass::Toolchain, tool, args, result) || result.exit_code != 0 || !platform::exists(out)) {
        error = "movie " + source + ": encoding failed, check JAGE_FFMPEG and the video encoders. " + result.stderr_text;
        return false;
    }
    source = out;
    return true;
}
}
