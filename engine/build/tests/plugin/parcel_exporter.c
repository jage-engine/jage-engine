// An invented platform's exporter as a plug-in in plain C (manual 28, "Exporter plug-ins"): layout below image/data, its own option and package.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/types.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include "jage/build/exporter_plugin.h"

#ifndef PARCEL_INTERFACE
#define PARCEL_INTERFACE JAGE_EXPORTER_PLUGIN_VERSION
#endif

static const JageExporterHost* host;

typedef struct ParcelJob {
    char out[1024];
    char label[256];
} ParcelJob;

// the string value after `"key": "` from `at` on, copied into `out`; 0 when absent
static int json_string(const char* json, const char* at, const char* key, char* out, size_t cap) {
    char pattern[128];
    const char* p;
    size_t n = 0;
    (void)snprintf(pattern, sizeof pattern, "\"%s\": \"", key);
    p = strstr(at != NULL ? at : json, pattern);
    if (p == NULL || cap == 0) return 0;
    p += strlen(pattern);
    while (*p != '\0' && *p != '"' && n + 1 < cap) out[n++] = *p++;
    out[n] = '\0';
    return 1;
}

static void read_input(ParcelJob* job, const char* input) {
    const char* label = strstr(input, "\"label\"");
    job->out[0] = '\0';
    (void)json_string(input, NULL, "out", job->out, sizeof job->out);
    if (label != NULL) (void)json_string(input, label, "value", job->label, sizeof job->label);
}

static void* job_start(const char* input) {
    ParcelJob* job = (ParcelJob*)calloc(1, sizeof(ParcelJob));
    if (job != NULL) read_input(job, input);
    return job;
}
static void job_end(void* job) { free(job); }
static void job_input(void* job, const char* input) { read_input((ParcelJob*)job, input); }

static int check_options(void* job, JageExportCall* call) {
    if (((ParcelJob*)job)->label[0] != '\0') return 1;
    host->error(call, "a parcel build needs --label");
    return 0;
}
static void layout_folder(void* job, JageExportCall* call) { (void)job; host->answer(call, "path", "image/data"); }
static int earlier_in_layout(void* job) { (void)job; return 1; }
static int runtime_file(void* job, JageExportCall* call, const char* rel) {
    (void)job;
    if (strcmp(rel, "jage-player") != 0) return 1;
    host->answer(call, "path", "boot/player.bin");
    host->answer(call, "executable", "1");
    return 1;
}
static int meta_files(void* job, JageExportCall* call, const char* files_json) {
    const ParcelJob* j = (const ParcelJob*)job;
    (void)files_json;
    return host->file(call, -1, "parcel.txt", "meta", (const uint8_t*)j->label, strlen(j->label), NULL, 0);
}
static void owned(void* job, JageExportCall* call) { (void)job; host->answer(call, "path", "parcel.img"); }
static int earlier_own(void* job, const char* path, int earlier) { (void)job; return earlier && strcmp(path, "parcel.img") == 0; }
static void census(JageExportCall* call, const char* on) { (void)on; host->answer(call, "refused", "are compiled by the parcel toolchain, which no desktop system has"); }
static void host_tools(JageExportCall* call, const char* runtime) {
    (void)runtime;
    host->answer(call, "tool", "{\"name\": \"Parcel sealer\", \"version\": \"7\", \"purpose\": \"seals the image\"}");
}

#if PARCEL_INTERFACE >= 2
// the sealer JAGE_TEST_PARCEL_SEALER names, the runtime's platform beside it; "malformed" answers a finding no host reads
static void probe_host(JageExportCall* call, const char* runtime) {
    const char* sealer = getenv("JAGE_TEST_PARCEL_SEALER");
    char json[1400], platform_name[64] = "";
    (void)json_string(runtime, NULL, "platform", platform_name, sizeof platform_name);
    if (sealer != NULL && strcmp(sealer, "malformed") == 0) {
        host->answer(call, "finding", "{\"id\": \"Sealer Tool\", \"severity\": \"fatal\"}");
        host->answer(call, "finding", "{\"id\": \"tools\", \"severity\": \"ok\"}");
        host->answer(call, "finding", "{\"id\": \"twice\", \"severity\": \"ok\", \"summary\": \"first\"}");
        host->answer(call, "finding", "{\"id\": \"twice\", \"severity\": \"ok\", \"summary\": \"second\"}");
        host->answer(call, "finding", "{\"id\": \"escape\", \"severity\": \"warning\", \"summary\": \"red\\u001b[31m text\\u0007\", \"fix\": \"\\u009bfix\"}");
        return;
    }
    if (sealer != NULL && strcmp(sealer, "flood") == 0) {
        int i;
        for (i = 0; i < 70; ++i) {
            (void)snprintf(json, sizeof json, "{\"id\": \"part-%d\", \"severity\": \"ok\", \"summary\": \"part %d\"}", i, i);
            host->answer(call, "finding", json);
        }
        return;
    }
    if (sealer != NULL && strcmp(sealer, "hang") == 0)
        for (;;) (void)getchar();
    if (sealer != NULL && strcmp(sealer, "crash") == 0) abort();
#if defined(__linux__)
    if (sealer != NULL && strcmp(sealer, "dumpable") == 0) {
        (void)snprintf(json, sizeof json, "{\"id\": \"dumpable\", \"severity\": \"ok\", \"summary\": \"dumpable %d\"}", prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
        host->answer(call, "finding", json);
        return;
    }
#endif
    if (sealer != NULL && strcmp(sealer, "environment") == 0) {
        static const char* const names[] = {"JAGE_EXPORT_TOKEN", "JAGE_S3_SECRET_KEY", "JAGE_PACK_KEY_X", "STORE_PASS", "PARCEL_SDK_ROOT"};
        size_t i;
        for (i = 0; i < sizeof names / sizeof names[0]; ++i) {
            const char* value = getenv(names[i]);
            (void)snprintf(json, sizeof json, "{\"id\": \"environment-%u\", \"severity\": \"ok\", \"summary\": \"%s is [%s]\"}", (unsigned)i, names[i],
                           value != NULL && strchr(value, '"') == NULL && strchr(value, '\\') == NULL ? value : "");
            host->answer(call, "finding", json);
        }
        return;
    }
    if (sealer != NULL && strcmp(sealer, "noisy") == 0) {
        static char block[65536];
        memset(block, 'x', sizeof block);
        for (;;) (void)fwrite(block, 1, sizeof block, stdout);
    }
#if !defined(_WIN32)
    if (sealer != NULL && strcmp(sealer, "grandchild") == 0) {
        const char* pid_file = getenv("JAGE_TEST_PARCEL_PID_FILE");
        const pid_t pid = fork();
        if (pid == 0) {
            for (;;) (void)pause();
        }
        if (pid > 0 && pid_file != NULL) {
            FILE* f = fopen(pid_file, "wb");
            if (f != NULL) { (void)fprintf(f, "%d\n", (int)pid); (void)fclose(f); }
        }
        for (;;) (void)getchar();
    }
#endif
    if (sealer == NULL || sealer[0] == '\0' || strchr(sealer, '"') != NULL || strchr(sealer, '\\') != NULL) {
        host->answer(call, "finding",
                     "{\"id\": \"sealer\", \"severity\": \"error\", \"summary\": \"no Parcel sealer on this machine\", \"detail\": \"\", \"fix\": \"install the Parcel SDK and set JAGE_TEST_PARCEL_SEALER\"}");
        return;
    }
    (void)snprintf(json, sizeof json, "{\"id\": \"sealer\", \"severity\": \"ok\", \"summary\": \"Parcel sealer 7 for %s\", \"detail\": \"%s\", \"fix\": \"\"}", platform_name, sealer);
    host->answer(call, "finding", json);
}
#endif

// the package: the label and the written layout's build id, the build's report, line and stage
static int package(void* job, JageExportCall* call, const char* result_json) {
    const ParcelJob* j = (const ParcelJob*)job;
    char path[1200], id[80], json[1300];
    FILE* f;
    if (!json_string(result_json, NULL, "build_id", id, sizeof id)) { host->error(call, "the build named no build id"); return 0; }
    (void)snprintf(path, sizeof path, "%s/parcel.img", j->out);
    f = fopen(path, "wb");
    if (f == NULL) { host->error(call, "cannot write parcel.img"); return 0; }
    (void)fprintf(f, "%s\n%s\n", j->label, id);
    (void)fclose(f);
    (void)snprintf(json, sizeof json, "\"%s\"", path);
    host->report(call, "image", json);
    host->line(call, "  parcel image sealed");
    host->answer(call, "stage", "image");
    host->answer(call, "app", path);
    return 1;
}

static const JageExporterOption options[] = {{"label", "text"}};

static const JageExporterPlugin plugin = {
    .version = PARCEL_INTERFACE,
    .size = sizeof(JageExporterPlugin),
    .name = "parcel",
    .display_name = "Parcel",
    .family = "console",
    .options = options,
    .option_count = 1,
    .census = census,
    .host_tools = host_tools,
    .job_start = job_start,
    .job_end = job_end,
    .job_input = job_input,
    .check_options = check_options,
    .layout_folder = layout_folder,
    .earlier_in_layout = earlier_in_layout,
    .runtime_file = runtime_file,
    .meta_files = meta_files,
    .owned = owned,
    .earlier_own = earlier_own,
    .package = package,
#if PARCEL_INTERFACE >= 2
    .probe_host = probe_host,
#endif
};

// the test reads JAGE_TEST_PLUGIN_MARKER to see whether, and which, plug-in was ever loaded
JAGE_EXPORTER_PLUGIN_API const JageExporterPlugin* jage_exporter_plugin(const JageExporterHost* h) {
    const char* marker = getenv("JAGE_TEST_PLUGIN_MARKER");
    if (marker != NULL && marker[0] != '\0') {
        FILE* f = fopen(marker, "ab");
        if (f != NULL) { (void)fprintf(f, "loaded %u\n", (unsigned)PARCEL_INTERFACE); (void)fclose(f); }
    }
    /* as a plug-in built against the header of its own version: no other host version */
    if (h == NULL || h->version != PARCEL_INTERFACE) return NULL;
    host = h;
    return &plugin;
}
