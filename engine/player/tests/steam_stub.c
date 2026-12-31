// Test-only native library with the Steam flat entry points of the startup gate and of a Web API ticket request (manual 28, "Steam app id").
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define JAGE_STEAM_STUB_EXPORT __declspec(dllexport)
#else
#define JAGE_STEAM_STUB_EXPORT __attribute__((visibility("default")))
#endif

#define STUB_TICKET_BYTES 234
#define STUB_TICKET_CALLBACK 168

// Steam's own packing: 8 on Windows, 4 elsewhere
#if defined(_WIN32)
#pragma pack(push, 8)
#else
#pragma pack(push, 4)
#endif
typedef struct {
    int32_t user;
    int32_t callback;
    uint8_t* param;
    int32_t size;
} stub_callback_msg;
typedef struct {
    uint32_t ticket;
    int32_t result;
    int32_t size;
    uint8_t bytes[2560];
} stub_ticket_response;
#pragma pack(pop)

static uint32_t g_active_app_id = 0;
static int g_utils_token = 1;
static int g_user_token = 2;
static uint32_t g_frames = 0;
static uint32_t g_asked = 0;
static uint32_t g_due = 0;
static stub_ticket_response g_response;

static int read_mode(char* buf, size_t cap) {
#if defined(_WIN32)
    DWORD n = GetEnvironmentVariableA("JAGE_TEST_STEAM_STUB_MODE", buf, (DWORD)cap);
    if (n == 0 || n >= cap) return 0;
    return 1;
#else
    const char* v = getenv("JAGE_TEST_STEAM_STUB_MODE");
    if (v == NULL || v[0] == '\0') return 0;
    size_t len = strlen(v);
    if (len >= cap) len = cap - 1;
    memcpy(buf, v, len);
    buf[len] = '\0';
    return 1;
#endif
}

static void write_err(char* out, const char* msg) {
    if (out == NULL) return;
    size_t len = strlen(msg);
    if (len >= 1024) len = 1023;
    memcpy(out, msg, len);
    out[len] = '\0';
}

JAGE_STEAM_STUB_EXPORT int SteamAPI_InitFlat(char* err_msg) {
    char mode[64];
    g_active_app_id = 0;
    if (read_mode(mode, sizeof(mode)) && strncmp(mode, "ok:", 3) == 0) {
        unsigned long parsed = strtoul(mode + 3, NULL, 10);
        g_active_app_id = (uint32_t)parsed;
        write_err(err_msg, "");
        return 0;
    }
    write_err(err_msg, "Steam client is not running (test stub)");
    return 2;
}

// mode "outside": started outside Steam, which starts the game again
JAGE_STEAM_STUB_EXPORT bool SteamAPI_RestartAppIfNecessary(uint32_t app_id) {
    char mode[64];
    return app_id != 0 && read_mode(mode, sizeof(mode)) && strcmp(mode, "outside") == 0;
}

JAGE_STEAM_STUB_EXPORT void SteamAPI_Shutdown(void) {
    g_active_app_id = 0;
}

JAGE_STEAM_STUB_EXPORT void* SteamAPI_SteamUtils_v010(void) {
    return &g_utils_token;
}

JAGE_STEAM_STUB_EXPORT void* SteamAPI_SteamUtils_v011(void) {
    return &g_utils_token;
}

JAGE_STEAM_STUB_EXPORT uint32_t SteamAPI_ISteamUtils_GetAppID(void* self) {
    (void)self;
    return g_active_app_id;
}

JAGE_STEAM_STUB_EXPORT void SteamAPI_ManualDispatch_Init(void) {}

JAGE_STEAM_STUB_EXPORT int32_t SteamAPI_GetHSteamPipe(void) {
    return 1;
}

JAGE_STEAM_STUB_EXPORT void SteamAPI_ManualDispatch_RunFrame(int32_t pipe) {
    (void)pipe;
    ++g_frames;
}

// the response of a ticket request, once, two frames after the request
JAGE_STEAM_STUB_EXPORT bool SteamAPI_ManualDispatch_GetNextCallback(int32_t pipe, stub_callback_msg* msg) {
    (void)pipe;
    if (g_due == 0 || g_frames < g_due || msg == NULL) return false;
    g_due = 0;
    msg->user = 1;
    msg->callback = STUB_TICKET_CALLBACK;
    msg->param = (uint8_t*)&g_response;
    msg->size = (int32_t)sizeof(g_response);
    return true;
}

JAGE_STEAM_STUB_EXPORT void SteamAPI_ManualDispatch_FreeLastCallback(int32_t pipe) {
    (void)pipe;
}

JAGE_STEAM_STUB_EXPORT void* SteamAPI_SteamUser_v023(void) {
    return &g_user_token;
}

// logged on from the second frame of an initialized client
JAGE_STEAM_STUB_EXPORT bool SteamAPI_ISteamUser_BLoggedOn(void* self) {
    (void)self;
    return g_active_app_id != 0 && g_frames >= 2;
}

// the first request answers the invalid handle 0; each further one a handle and a ticket whose bytes follow from the identity
JAGE_STEAM_STUB_EXPORT uint32_t SteamAPI_ISteamUser_GetAuthTicketForWebApi(void* self, const char* identity) {
    (void)self;
    if (g_active_app_id == 0 || g_frames < 2 || identity == NULL) return 0;
    if (++g_asked == 1) return 0;
    uint32_t hash = 2166136261u;
    for (const char* c = identity; *c != '\0'; ++c) hash = (hash ^ (uint8_t)*c) * 16777619u;
    memset(&g_response, 0, sizeof(g_response));
    g_response.ticket = 0x5100u + g_asked;
    g_response.result = 1;
    g_response.size = STUB_TICKET_BYTES;
    for (uint32_t i = 0; i < STUB_TICKET_BYTES; ++i) g_response.bytes[i] = (uint8_t)(((hash >> (8u * (i & 3u))) + i * 31u) & 0xFFu);
    g_due = g_frames + 2;
    return g_response.ticket;
}

JAGE_STEAM_STUB_EXPORT void SteamAPI_ISteamUser_CancelAuthTicket(void* self, uint32_t ticket) {
    (void)self;
    (void)ticket;
}
