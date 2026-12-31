// source: own, manual 15 "Renderer features"
// The full-screen triangle as a stand-alone vertex stage, for full-screen shaders without their own vsMain.
import bindless;
import post_common;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }
