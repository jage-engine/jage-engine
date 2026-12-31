#pragma once
// OpenGL ES 3.0 and 3.1 and EGL 1.4 as the GL device calls them: own declarations, every function loaded by name (manual 08, "OpenGL ES device").
#include <cstddef>
#include <cstdint>

namespace jage::rhi::gles {

using GLenum = unsigned int;
using GLboolean = unsigned char;
using GLbitfield = unsigned int;
using GLint = int;
using GLuint = unsigned int;
using GLsizei = int;
using GLfloat = float;
using GLchar = char;
using GLubyte = unsigned char;
using GLint64 = std::int64_t;
using GLuint64 = std::uint64_t;
using GLintptr = std::intptr_t;
using GLsizeiptr = std::intptr_t;
using GLsync = struct GLsyncOpaque*;
using GLDEBUGPROC = void (*)(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar* message, const void* user);

constexpr GLuint GL_INVALID_INDEX = 0xFFFFFFFFu;
constexpr GLuint64 GL_TIMEOUT_IGNORED = 0xFFFFFFFFFFFFFFFFull;
constexpr GLenum GL_NO_ERROR = 0;
constexpr GLenum GL_INVALID_ENUM = 0x0500;
constexpr GLenum GL_INVALID_VALUE = 0x0501;
constexpr GLenum GL_INVALID_OPERATION = 0x0502;
constexpr GLenum GL_OUT_OF_MEMORY = 0x0505;
constexpr GLenum GL_INVALID_FRAMEBUFFER_OPERATION = 0x0506;
constexpr GLenum GL_CONTEXT_LOST = 0x0507;
constexpr GLenum GL_VENDOR = 0x1F00;
constexpr GLenum GL_RENDERER = 0x1F01;
constexpr GLenum GL_VERSION = 0x1F02;
constexpr GLenum GL_SHADING_LANGUAGE_VERSION = 0x8B8C;
constexpr GLenum GL_EXTENSIONS = 0x1F03;
constexpr GLenum GL_NUM_EXTENSIONS = 0x821D;
constexpr GLenum GL_MAJOR_VERSION = 0x821B;
constexpr GLenum GL_MINOR_VERSION = 0x821C;
constexpr GLenum GL_MAX_TEXTURE_SIZE = 0x0D33;
constexpr GLenum GL_MAX_TEXTURE_IMAGE_UNITS = 0x8872;
constexpr GLenum GL_MAX_VERTEX_UNIFORM_BLOCKS = 0x8A2B;
constexpr GLenum GL_MAX_FRAGMENT_UNIFORM_BLOCKS = 0x8A2D;
constexpr GLenum GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS = 0x8B4C;
constexpr GLenum GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS = 0x8B4D;
constexpr GLenum GL_MAX_SAMPLES = 0x8D57;
constexpr GLenum GL_MAX_UNIFORM_BLOCK_SIZE = 0x8A30;
constexpr GLenum GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT = 0x8A34;
constexpr GLenum GL_MAX_UNIFORM_BUFFER_BINDINGS = 0x8A2F;
constexpr GLenum GL_MAX_DRAW_BUFFERS = 0x8824;
constexpr GLenum GL_MAX_COLOR_ATTACHMENTS = 0x8CDF;
constexpr GLenum GL_NUM_PROGRAM_BINARY_FORMATS = 0x87FE;
constexpr GLenum GL_PROGRAM_BINARY_FORMATS = 0x87FF;
constexpr GLenum GL_PROGRAM_BINARY_LENGTH = 0x8741;
constexpr GLenum GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS = 0x8C8A;
constexpr GLenum GL_MAX_3D_TEXTURE_SIZE = 0x8073;
constexpr GLenum GL_MAX_ARRAY_TEXTURE_LAYERS = 0x88FF;
constexpr GLenum GL_MAX_CUBE_MAP_TEXTURE_SIZE = 0x851C;
constexpr GLenum GL_MAX_VERTEX_ATTRIBS = 0x8869;
constexpr GLenum GL_NUM_COMPRESSED_TEXTURE_FORMATS = 0x86A2;
constexpr GLenum GL_COMPRESSED_TEXTURE_FORMATS = 0x86A3;
constexpr GLenum GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS = 0x90EB;
constexpr GLenum GL_MAX_COMPUTE_SHARED_MEMORY_SIZE = 0x8262;
constexpr GLenum GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS = 0x90DB;
constexpr GLenum GL_MAX_COMPUTE_IMAGE_UNIFORMS = 0x91BD;
constexpr GLenum GL_MAX_COMPUTE_WORK_GROUP_SIZE = 0x91BF;
constexpr GLenum GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT = 0x90DF;
constexpr GLenum GL_MAX_SHADER_STORAGE_BLOCK_SIZE = 0x90DE;
constexpr GLenum GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS = 0x90DD;
constexpr GLenum GL_MAX_IMAGE_UNITS = 0x8F38;
constexpr GLenum GL_ARRAY_BUFFER = 0x8892;
constexpr GLenum GL_ELEMENT_ARRAY_BUFFER = 0x8893;
constexpr GLenum GL_UNIFORM_BUFFER = 0x8A11;
constexpr GLenum GL_COPY_READ_BUFFER = 0x8F36;
constexpr GLenum GL_COPY_WRITE_BUFFER = 0x8F37;
constexpr GLenum GL_PIXEL_PACK_BUFFER = 0x88EB;
constexpr GLenum GL_PIXEL_UNPACK_BUFFER = 0x88EC;
constexpr GLenum GL_TRANSFORM_FEEDBACK_BUFFER = 0x8C8E;
constexpr GLenum GL_SHADER_STORAGE_BUFFER = 0x90D2;
constexpr GLenum GL_DRAW_INDIRECT_BUFFER = 0x8F3F;
constexpr GLenum GL_DISPATCH_INDIRECT_BUFFER = 0x90EE;
constexpr GLenum GL_STATIC_DRAW = 0x88E4;
constexpr GLenum GL_DYNAMIC_DRAW = 0x88E8;
constexpr GLenum GL_STREAM_DRAW = 0x88E0;
constexpr GLenum GL_STREAM_READ = 0x88E1;
constexpr GLenum GL_DYNAMIC_COPY = 0x88EA;
constexpr GLenum GL_MAP_READ_BIT = 0x0001;
constexpr GLenum GL_MAP_WRITE_BIT = 0x0002;
constexpr GLenum GL_MAP_INVALIDATE_RANGE_BIT = 0x0004;
constexpr GLenum GL_MAP_UNSYNCHRONIZED_BIT = 0x0020;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_TEXTURE_3D = 0x806F;
constexpr GLenum GL_TEXTURE_2D_ARRAY = 0x8C1A;
constexpr GLenum GL_TEXTURE_CUBE_MAP = 0x8513;
constexpr GLenum GL_TEXTURE_CUBE_MAP_POSITIVE_X = 0x8515;
constexpr GLenum GL_TEXTURE0 = 0x84C0;
constexpr GLenum GL_RENDERBUFFER = 0x8D41;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
constexpr GLenum GL_READ_FRAMEBUFFER = 0x8CA8;
constexpr GLenum GL_DRAW_FRAMEBUFFER = 0x8CA9;
constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum GL_DEPTH_ATTACHMENT = 0x8D00;
constexpr GLenum GL_STENCIL_ATTACHMENT = 0x8D20;
constexpr GLenum GL_DEPTH_STENCIL_ATTACHMENT = 0x821A;
constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum GL_BACK = 0x0405;
constexpr GLenum GL_NONE = 0;
constexpr GLenum GL_COLOR = 0x1800;
constexpr GLenum GL_DEPTH = 0x1801;
constexpr GLenum GL_STENCIL = 0x1802;
constexpr GLenum GL_DEPTH_STENCIL = 0x84F9;
constexpr GLenum GL_TEXTURE_BASE_LEVEL = 0x813C;
constexpr GLenum GL_TEXTURE_MAX_LEVEL = 0x813D;
constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr GLenum GL_TEXTURE_WRAP_S = 0x2802;
constexpr GLenum GL_TEXTURE_WRAP_T = 0x2803;
constexpr GLenum GL_TEXTURE_WRAP_R = 0x8072;
constexpr GLenum GL_TEXTURE_MIN_LOD = 0x813A;
constexpr GLenum GL_TEXTURE_MAX_LOD = 0x813B;
constexpr GLenum GL_TEXTURE_COMPARE_MODE = 0x884C;
constexpr GLenum GL_TEXTURE_COMPARE_FUNC = 0x884D;
constexpr GLenum GL_COMPARE_REF_TO_TEXTURE = 0x884E;
constexpr GLenum GL_TEXTURE_MAX_ANISOTROPY_EXT = 0x84FE;
constexpr GLenum GL_TEXTURE_BORDER_COLOR_EXT = 0x1004;
constexpr GLenum GL_CLAMP_TO_BORDER_EXT = 0x812D;
constexpr GLenum GL_MIRROR_CLAMP_TO_EDGE_EXT = 0x8743;
constexpr GLenum GL_NEAREST = 0x2600;
constexpr GLenum GL_LINEAR = 0x2601;
constexpr GLenum GL_NEAREST_MIPMAP_NEAREST = 0x2700;
constexpr GLenum GL_LINEAR_MIPMAP_NEAREST = 0x2701;
constexpr GLenum GL_NEAREST_MIPMAP_LINEAR = 0x2702;
constexpr GLenum GL_LINEAR_MIPMAP_LINEAR = 0x2703;
constexpr GLenum GL_REPEAT = 0x2901;
constexpr GLenum GL_MIRRORED_REPEAT = 0x8370;
constexpr GLenum GL_CLAMP_TO_EDGE = 0x812F;
constexpr GLenum GL_NEVER = 0x0200;
constexpr GLenum GL_LESS = 0x0201;
constexpr GLenum GL_EQUAL = 0x0202;
constexpr GLenum GL_LEQUAL = 0x0203;
constexpr GLenum GL_GREATER = 0x0204;
constexpr GLenum GL_NOTEQUAL = 0x0205;
constexpr GLenum GL_GEQUAL = 0x0206;
constexpr GLenum GL_ALWAYS = 0x0207;
constexpr GLenum GL_KEEP = 0x1E00;
constexpr GLenum GL_ZERO = 0;
constexpr GLenum GL_REPLACE = 0x1E01;
constexpr GLenum GL_INCR = 0x1E02;
constexpr GLenum GL_DECR = 0x1E03;
constexpr GLenum GL_INVERT = 0x150A;
constexpr GLenum GL_INCR_WRAP = 0x8507;
constexpr GLenum GL_DECR_WRAP = 0x8508;
constexpr GLenum GL_ONE = 1;
constexpr GLenum GL_SRC_COLOR = 0x0300;
constexpr GLenum GL_ONE_MINUS_SRC_COLOR = 0x0301;
constexpr GLenum GL_SRC_ALPHA = 0x0302;
constexpr GLenum GL_ONE_MINUS_SRC_ALPHA = 0x0303;
constexpr GLenum GL_DST_COLOR = 0x0306;
constexpr GLenum GL_ONE_MINUS_DST_COLOR = 0x0307;
constexpr GLenum GL_DST_ALPHA = 0x0304;
constexpr GLenum GL_ONE_MINUS_DST_ALPHA = 0x0305;
constexpr GLenum GL_FUNC_ADD = 0x8006;
constexpr GLenum GL_FUNC_SUBTRACT = 0x800A;
constexpr GLenum GL_FUNC_REVERSE_SUBTRACT = 0x800B;
constexpr GLenum GL_MIN = 0x8007;
constexpr GLenum GL_MAX = 0x8008;
constexpr GLenum GL_BLEND = 0x0BE2;
constexpr GLenum GL_DEPTH_TEST = 0x0B71;
constexpr GLenum GL_STENCIL_TEST = 0x0B90;
constexpr GLenum GL_CULL_FACE = 0x0B44;
constexpr GLenum GL_SCISSOR_TEST = 0x0C11;
constexpr GLenum GL_POLYGON_OFFSET_FILL = 0x8037;
constexpr GLenum GL_SAMPLE_ALPHA_TO_COVERAGE = 0x809E;
constexpr GLenum GL_RASTERIZER_DISCARD = 0x8C89;
constexpr GLenum GL_PRIMITIVE_RESTART_FIXED_INDEX = 0x8D69;
constexpr GLenum GL_FRONT = 0x0404;
constexpr GLenum GL_FRONT_AND_BACK = 0x0408;
constexpr GLenum GL_CW = 0x0900;
constexpr GLenum GL_CCW = 0x0901;
constexpr GLenum GL_TRIANGLES = 0x0004;
constexpr GLenum GL_TRIANGLE_STRIP = 0x0005;
constexpr GLenum GL_LINES = 0x0001;
constexpr GLenum GL_POINTS = 0x0000;
constexpr GLenum GL_BYTE = 0x1400;
constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
constexpr GLenum GL_SHORT = 0x1402;
constexpr GLenum GL_UNSIGNED_SHORT = 0x1403;
constexpr GLenum GL_INT = 0x1404;
constexpr GLenum GL_UNSIGNED_INT = 0x1405;
constexpr GLenum GL_FLOAT = 0x1406;
constexpr GLenum GL_HALF_FLOAT = 0x140B;
constexpr GLenum GL_UNSIGNED_INT_2_10_10_10_REV = 0x8368;
constexpr GLenum GL_UNSIGNED_INT_10F_11F_11F_REV = 0x8C3B;
constexpr GLenum GL_FLOAT_32_UNSIGNED_INT_24_8_REV = 0x8DAD;
constexpr GLenum GL_UNSIGNED_INT_24_8 = 0x84FA;
constexpr GLenum GL_RED = 0x1903;
constexpr GLenum GL_RG = 0x8227;
constexpr GLenum GL_RGB = 0x1907;
constexpr GLenum GL_RGBA = 0x1908;
constexpr GLenum GL_RED_INTEGER = 0x8D94;
constexpr GLenum GL_RG_INTEGER = 0x8228;
constexpr GLenum GL_RGBA_INTEGER = 0x8D99;
constexpr GLenum GL_DEPTH_COMPONENT = 0x1902;
constexpr GLenum GL_R8 = 0x8229;
constexpr GLenum GL_RG8 = 0x822B;
constexpr GLenum GL_RGBA8 = 0x8058;
constexpr GLenum GL_SRGB8_ALPHA8 = 0x8C43;
constexpr GLenum GL_R16F = 0x822D;
constexpr GLenum GL_RG16F = 0x822F;
constexpr GLenum GL_RGBA16F = 0x881A;
constexpr GLenum GL_R16UI = 0x8234;
constexpr GLenum GL_R32F = 0x822E;
constexpr GLenum GL_RG32F = 0x8230;
constexpr GLenum GL_RGBA32F = 0x8814;
constexpr GLenum GL_R32UI = 0x8236;
constexpr GLenum GL_RG32UI = 0x823C;
constexpr GLenum GL_RGBA32UI = 0x8D70;
constexpr GLenum GL_RGBA8UI = 0x8D7C;
constexpr GLenum GL_R11F_G11F_B10F = 0x8C3A;
constexpr GLenum GL_RGB10_A2 = 0x8059;
constexpr GLenum GL_DEPTH_COMPONENT32F = 0x8CAC;
constexpr GLenum GL_DEPTH32F_STENCIL8 = 0x8CAD;
constexpr GLenum GL_DEPTH_COMPONENT16 = 0x81A5;
constexpr GLenum GL_R16_EXT = 0x822A;
constexpr GLenum GL_RG16_EXT = 0x822C;
constexpr GLenum GL_RGBA16_EXT = 0x805B;
constexpr GLenum GL_COMPRESSED_RGB8_ETC2 = 0x9274;
constexpr GLenum GL_COMPRESSED_SRGB8_ETC2 = 0x9275;
constexpr GLenum GL_COMPRESSED_RGBA8_ETC2_EAC = 0x9278;
constexpr GLenum GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC = 0x9279;
constexpr GLenum GL_COMPRESSED_R11_EAC = 0x9270;
constexpr GLenum GL_COMPRESSED_RG11_EAC = 0x9272;
constexpr GLenum GL_COMPRESSED_RGBA_ASTC_4x4_KHR = 0x93B0;
constexpr GLenum GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR = 0x93D0;
constexpr GLenum GL_COMPRESSED_RGBA_ASTC_5x5_KHR = 0x93B2;
constexpr GLenum GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x5_KHR = 0x93D2;
constexpr GLenum GL_COMPRESSED_RGBA_ASTC_6x6_KHR = 0x93B4;
constexpr GLenum GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR = 0x93D4;
constexpr GLenum GL_COMPRESSED_RGBA_ASTC_8x8_KHR = 0x93B7;
constexpr GLenum GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR = 0x93D7;
constexpr GLenum GL_UNPACK_ALIGNMENT = 0x0CF5;
constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;
constexpr GLenum GL_UNPACK_ROW_LENGTH = 0x0CF2;
constexpr GLenum GL_PACK_ROW_LENGTH = 0x0D02;
constexpr GLenum GL_UNPACK_IMAGE_HEIGHT = 0x806E;
constexpr GLenum GL_UNPACK_SKIP_ROWS = 0x0CF3;
constexpr GLenum GL_UNPACK_SKIP_PIXELS = 0x0CF4;
constexpr GLenum GL_PACK_SKIP_ROWS = 0x0D03;
constexpr GLenum GL_PACK_SKIP_PIXELS = 0x0D04;
constexpr GLenum GL_IMPLEMENTATION_COLOR_READ_FORMAT = 0x8B9B;
constexpr GLenum GL_IMPLEMENTATION_COLOR_READ_TYPE = 0x8B9A;
constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
constexpr GLenum GL_COMPUTE_SHADER = 0x91B9;
constexpr GLenum GL_COMPILE_STATUS = 0x8B81;
constexpr GLenum GL_LINK_STATUS = 0x8B82;
constexpr GLenum GL_INFO_LOG_LENGTH = 0x8B84;
constexpr GLenum GL_INTERLEAVED_ATTRIBS = 0x8C8C;
constexpr GLenum GL_TRANSFORM_FEEDBACK_VARYINGS = 0x8C83;
constexpr GLenum GL_ACTIVE_UNIFORM_BLOCKS = 0x8A36;
constexpr GLenum GL_UNIFORM_BLOCK_DATA_SIZE = 0x8A40;
constexpr GLenum GL_PROGRAM_BINARY_RETRIEVABLE_HINT = 0x8257;
constexpr GLenum GL_COMPLETION_STATUS_KHR = 0x91B1;
constexpr GLenum GL_COLOR_BUFFER_BIT = 0x00004000;
constexpr GLenum GL_DEPTH_BUFFER_BIT = 0x00000100;
constexpr GLenum GL_STENCIL_BUFFER_BIT = 0x00000400;
constexpr GLenum GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
constexpr GLenum GL_SYNC_FLUSH_COMMANDS_BIT = 0x00000001;
constexpr GLenum GL_ALREADY_SIGNALED = 0x911A;
constexpr GLenum GL_TIMEOUT_EXPIRED = 0x911B;
constexpr GLenum GL_CONDITION_SATISFIED = 0x911C;
constexpr GLenum GL_WAIT_FAILED = 0x911D;
constexpr GLenum GL_TIMESTAMP_EXT = 0x8E28;
constexpr GLenum GL_QUERY_RESULT = 0x8866;
constexpr GLenum GL_QUERY_RESULT_AVAILABLE = 0x8867;
constexpr GLenum GL_GPU_DISJOINT_EXT = 0x8FBB;
constexpr GLenum GL_TEXTURE_FETCH_BARRIER_BIT = 0x00000008;
constexpr GLenum GL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020;
constexpr GLenum GL_FRAMEBUFFER_BARRIER_BIT = 0x00000400;
constexpr GLenum GL_SHADER_STORAGE_BARRIER_BIT = 0x00002000;
constexpr GLenum GL_BUFFER_UPDATE_BARRIER_BIT = 0x00000200;
constexpr GLenum GL_PIXEL_BUFFER_BARRIER_BIT = 0x00000080;
constexpr GLenum GL_TEXTURE_UPDATE_BARRIER_BIT = 0x00000100;
constexpr GLenum GL_COMMAND_BARRIER_BIT = 0x00000040;
constexpr GLenum GL_UNIFORM_BARRIER_BIT = 0x00000004;
constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT = 0x00000001;
constexpr GLenum GL_ELEMENT_ARRAY_BARRIER_BIT = 0x00000002;
constexpr GLenum GL_ALL_BARRIER_BITS = 0xFFFFFFFF;
constexpr GLenum GL_READ_ONLY = 0x88B8;
constexpr GLenum GL_WRITE_ONLY = 0x88B9;
constexpr GLenum GL_READ_WRITE = 0x88BA;
constexpr GLenum GL_DEBUG_OUTPUT_KHR = 0x92E0;
constexpr GLenum GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR = 0x8242;
constexpr GLenum GL_DEBUG_SEVERITY_HIGH_KHR = 0x9146;
constexpr GLenum GL_DEBUG_SEVERITY_MEDIUM_KHR = 0x9147;
constexpr GLenum GL_DEBUG_SEVERITY_LOW_KHR = 0x9148;
constexpr GLenum GL_DEBUG_SEVERITY_NOTIFICATION_KHR = 0x826B;
constexpr GLenum GL_DEBUG_TYPE_ERROR_KHR = 0x824C;
constexpr GLenum GL_DEBUG_TYPE_PUSH_GROUP_KHR = 0x8269;
constexpr GLenum GL_DEBUG_TYPE_POP_GROUP_KHR = 0x826A;
constexpr GLenum GL_DEBUG_SOURCE_APPLICATION_KHR = 0x824A;
constexpr GLenum GL_FLOAT_VEC2 = 0x8B50;
constexpr GLenum GL_FLOAT_VEC3 = 0x8B51;
constexpr GLenum GL_FLOAT_VEC4 = 0x8B52;
constexpr GLenum GL_INT_VEC2 = 0x8B53;
constexpr GLenum GL_INT_VEC3 = 0x8B54;
constexpr GLenum GL_INT_VEC4 = 0x8B55;
constexpr GLenum GL_UNSIGNED_INT_VEC2 = 0x8DC6;
constexpr GLenum GL_UNSIGNED_INT_VEC3 = 0x8DC7;
constexpr GLenum GL_UNSIGNED_INT_VEC4 = 0x8DC8;
constexpr GLenum GL_TEXTURE_EXTERNAL_OES = 0x8D65;

// The base level: what OpenGL ES 3.0 and WebGL2 share, loaded on every class.
#define JAGE_GLES30_FUNCTIONS(X) \
    X(void, glActiveTexture, (GLenum texture)) \
    X(void, glAttachShader, (GLuint program, GLuint shader)) \
    X(void, glBeginQuery, (GLenum target, GLuint id)) \
    X(void, glBeginTransformFeedback, (GLenum mode)) \
    X(void, glBindAttribLocation, (GLuint program, GLuint index, const GLchar* name)) \
    X(void, glBindBuffer, (GLenum target, GLuint buffer)) \
    X(void, glBindBufferBase, (GLenum target, GLuint index, GLuint buffer)) \
    X(void, glBindBufferRange, (GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size)) \
    X(void, glBindFramebuffer, (GLenum target, GLuint framebuffer)) \
    X(void, glBindRenderbuffer, (GLenum target, GLuint renderbuffer)) \
    X(void, glBindSampler, (GLuint unit, GLuint sampler)) \
    X(void, glBindTexture, (GLenum target, GLuint texture)) \
    X(void, glBindVertexArray, (GLuint array)) \
    X(void, glBlendEquationSeparate, (GLenum mode_rgb, GLenum mode_alpha)) \
    X(void, glBlendFuncSeparate, (GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha)) \
    X(void, glBlitFramebuffer, (GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)) \
    X(void, glBufferData, (GLenum target, GLsizeiptr size, const void* data, GLenum usage)) \
    X(void, glBufferSubData, (GLenum target, GLintptr offset, GLsizeiptr size, const void* data)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum target)) \
    X(void, glClearBufferfi, (GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil)) \
    X(void, glClearBufferfv, (GLenum buffer, GLint drawbuffer, const GLfloat* value)) \
    X(void, glClearBufferiv, (GLenum buffer, GLint drawbuffer, const GLint* value)) \
    X(void, glClearBufferuiv, (GLenum buffer, GLint drawbuffer, const GLuint* value)) \
    X(GLenum, glClientWaitSync, (GLsync sync, GLbitfield flags, GLuint64 timeout)) \
    X(void, glColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a)) \
    X(void, glCompileShader, (GLuint shader)) \
    X(void, glCompressedTexSubImage2D, (GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLsizei size, const void* data)) \
    X(void, glCompressedTexSubImage3D, (GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei size, const void* data)) \
    X(void, glCopyBufferSubData, (GLenum read_target, GLenum write_target, GLintptr read_offset, GLintptr write_offset, GLsizeiptr size)) \
    X(GLuint, glCreateProgram, ()) \
    X(GLuint, glCreateShader, (GLenum type)) \
    X(void, glCullFace, (GLenum mode)) \
    X(void, glDeleteBuffers, (GLsizei n, const GLuint* buffers)) \
    X(void, glDeleteFramebuffers, (GLsizei n, const GLuint* framebuffers)) \
    X(void, glDeleteProgram, (GLuint program)) \
    X(void, glDeleteQueries, (GLsizei n, const GLuint* ids)) \
    X(void, glDeleteRenderbuffers, (GLsizei n, const GLuint* renderbuffers)) \
    X(void, glDeleteSamplers, (GLsizei n, const GLuint* samplers)) \
    X(void, glDeleteShader, (GLuint shader)) \
    X(void, glDeleteSync, (GLsync sync)) \
    X(void, glDeleteTextures, (GLsizei n, const GLuint* textures)) \
    X(void, glDeleteVertexArrays, (GLsizei n, const GLuint* arrays)) \
    X(void, glDepthFunc, (GLenum func)) \
    X(void, glDepthMask, (GLboolean flag)) \
    X(void, glDisable, (GLenum cap)) \
    X(void, glDisableVertexAttribArray, (GLuint index)) \
    X(void, glDrawArraysInstanced, (GLenum mode, GLint first, GLsizei count, GLsizei instances)) \
    X(void, glDrawBuffers, (GLsizei n, const GLenum* bufs)) \
    X(void, glDrawElementsInstanced, (GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instances)) \
    X(void, glEnable, (GLenum cap)) \
    X(void, glEnableVertexAttribArray, (GLuint index)) \
    X(void, glEndQuery, (GLenum target)) \
    X(void, glEndTransformFeedback, ()) \
    X(GLsync, glFenceSync, (GLenum condition, GLbitfield flags)) \
    X(void, glFinish, ()) \
    X(void, glFlush, ()) \
    X(void, glFramebufferRenderbuffer, (GLenum target, GLenum attachment, GLenum rb_target, GLuint renderbuffer)) \
    X(void, glFramebufferTexture2D, (GLenum target, GLenum attachment, GLenum tex_target, GLuint texture, GLint level)) \
    X(void, glFramebufferTextureLayer, (GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer)) \
    X(void, glFrontFace, (GLenum mode)) \
    X(void, glGenBuffers, (GLsizei n, GLuint* buffers)) \
    X(void, glGenFramebuffers, (GLsizei n, GLuint* framebuffers)) \
    X(void, glGenQueries, (GLsizei n, GLuint* ids)) \
    X(void, glGenRenderbuffers, (GLsizei n, GLuint* renderbuffers)) \
    X(void, glGenSamplers, (GLsizei n, GLuint* samplers)) \
    X(void, glGenTextures, (GLsizei n, GLuint* textures)) \
    X(void, glGenVertexArrays, (GLsizei n, GLuint* arrays)) \
    X(void, glGetActiveUniformBlockiv, (GLuint program, GLuint index, GLenum pname, GLint* params)) \
    X(void, glGetBufferParameteriv, (GLenum target, GLenum pname, GLint* params)) \
    X(GLenum, glGetError, ()) \
    X(void, glGetInteger64v, (GLenum pname, GLint64* data)) \
    X(void, glGetIntegerv, (GLenum pname, GLint* data)) \
    X(void, glGetIntegeri_v, (GLenum target, GLuint index, GLint* data)) \
    X(void, glGetInternalformativ, (GLenum target, GLenum format, GLenum pname, GLsizei count, GLint* params)) \
    X(void, glGetProgramBinary, (GLuint program, GLsizei size, GLsizei* length, GLenum* format, void* binary)) \
    X(void, glGetProgramInfoLog, (GLuint program, GLsizei size, GLsizei* length, GLchar* log)) \
    X(void, glGetProgramiv, (GLuint program, GLenum pname, GLint* params)) \
    X(void, glGetQueryObjectuiv, (GLuint id, GLenum pname, GLuint* params)) \
    X(void, glGetShaderInfoLog, (GLuint shader, GLsizei size, GLsizei* length, GLchar* log)) \
    X(void, glGetShaderiv, (GLuint shader, GLenum pname, GLint* params)) \
    X(const GLubyte*, glGetString, (GLenum name)) \
    X(const GLubyte*, glGetStringi, (GLenum name, GLuint index)) \
    X(void, glGetTransformFeedbackVarying, (GLuint program, GLuint index, GLsizei size, GLsizei* length, GLsizei* var_size, GLenum* type, GLchar* name)) \
    X(GLuint, glGetUniformBlockIndex, (GLuint program, const GLchar* name)) \
    X(GLint, glGetUniformLocation, (GLuint program, const GLchar* name)) \
    X(void, glInvalidateFramebuffer, (GLenum target, GLsizei n, const GLenum* attachments)) \
    X(void, glLinkProgram, (GLuint program)) \
    X(void*, glMapBufferRange, (GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)) \
    X(void, glPixelStorei, (GLenum pname, GLint param)) \
    X(void, glPolygonOffset, (GLfloat factor, GLfloat units)) \
    X(void, glProgramBinary, (GLuint program, GLenum format, const void* binary, GLsizei length)) \
    X(void, glProgramParameteri, (GLuint program, GLenum pname, GLint value)) \
    X(void, glReadBuffer, (GLenum src)) \
    X(void, glReadPixels, (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void* pixels)) \
    X(void, glRenderbufferStorageMultisample, (GLenum target, GLsizei samples, GLenum format, GLsizei width, GLsizei height)) \
    X(void, glSampleCoverage, (GLfloat value, GLboolean invert)) \
    X(void, glSamplerParameterf, (GLuint sampler, GLenum pname, GLfloat param)) \
    X(void, glSamplerParameteri, (GLuint sampler, GLenum pname, GLint param)) \
    X(void, glSamplerParameterfv, (GLuint sampler, GLenum pname, const GLfloat* param)) \
    X(void, glScissor, (GLint x, GLint y, GLsizei width, GLsizei height)) \
    X(void, glShaderSource, (GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths)) \
    X(void, glStencilFuncSeparate, (GLenum face, GLenum func, GLint ref, GLuint mask)) \
    X(void, glStencilMaskSeparate, (GLenum face, GLuint mask)) \
    X(void, glStencilOpSeparate, (GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass)) \
    X(void, glTexParameteri, (GLenum target, GLenum pname, GLint param)) \
    X(void, glTexStorage2D, (GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height)) \
    X(void, glTexStorage3D, (GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height, GLsizei depth)) \
    X(void, glTexSubImage2D, (GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, const void* pixels)) \
    X(void, glTexSubImage3D, (GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const void* pixels)) \
    X(void, glTransformFeedbackVaryings, (GLuint program, GLsizei count, const GLchar* const* varyings, GLenum mode)) \
    X(void, glUniform1i, (GLint location, GLint value)) \
    X(void, glUniform1iv, (GLint location, GLsizei count, const GLint* value)) \
    X(void, glUniformBlockBinding, (GLuint program, GLuint block, GLuint binding)) \
    X(GLboolean, glUnmapBuffer, (GLenum target)) \
    X(void, glUseProgram, (GLuint program)) \
    X(void, glVertexAttribDivisor, (GLuint index, GLuint divisor)) \
    X(void, glVertexAttribIPointer, (GLuint index, GLint size, GLenum type, GLsizei stride, const void* pointer)) \
    X(void, glVertexAttribPointer, (GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer)) \
    X(void, glViewport, (GLint x, GLint y, GLsizei width, GLsizei height)) \
    X(void, glDepthRangef, (GLfloat n, GLfloat f))

// OpenGL ES 3.1: compute, images, memory barriers and indirect draws; never loaded on a gl30 device.
#define JAGE_GLES31_FUNCTIONS(X) \
    X(void, glBindImageTexture, (GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format)) \
    X(void, glDispatchCompute, (GLuint x, GLuint y, GLuint z)) \
    X(void, glDispatchComputeIndirect, (GLintptr indirect)) \
    X(void, glDrawArraysIndirect, (GLenum mode, const void* indirect)) \
    X(void, glDrawElementsIndirect, (GLenum mode, GLenum type, const void* indirect)) \
    X(void, glMemoryBarrier, (GLbitfield barriers))

// Extensions, each loaded only where the driver lists it; a null entry means absent.
#define JAGE_GLES_EXT_FUNCTIONS(X) \
    X(void, glDebugMessageCallbackKHR, (GLDEBUGPROC callback, const void* user)) \
    X(void, glPushDebugGroupKHR, (GLenum source, GLuint id, GLsizei length, const GLchar* message)) \
    X(void, glPopDebugGroupKHR, ()) \
    X(void, glQueryCounterEXT, (GLuint id, GLenum target)) \
    X(void, glGetQueryObjectui64vEXT, (GLuint id, GLenum pname, GLuint64* params)) \
    X(void, glMaxShaderCompilerThreadsKHR, (GLuint count))

#define JAGE_GLES_DECLARE(ret, name, args) using PFN_##name = ret(*) args; PFN_##name name = nullptr;
struct Gl30 { JAGE_GLES30_FUNCTIONS(JAGE_GLES_DECLARE) };
struct Gl31 { JAGE_GLES31_FUNCTIONS(JAGE_GLES_DECLARE) };
struct GlExt { JAGE_GLES_EXT_FUNCTIONS(JAGE_GLES_DECLARE) };
#undef JAGE_GLES_DECLARE

using ProcLoader = void* (*)(const char* name, void* user);
// Every entry of the table by name; false naming the first one the driver does not give.
[[nodiscard]] bool load(Gl30& gl, ProcLoader loader, void* user, const char*& missing) noexcept;
[[nodiscard]] bool load(Gl31& gl, ProcLoader loader, void* user, const char*& missing) noexcept;
void load(GlExt& gl, ProcLoader loader, void* user) noexcept;

}  // namespace jage::rhi::gles
