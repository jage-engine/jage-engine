/* An exporter plug-in's C interface, hook for hook jage::build::Exporter and ExportJob; NULL keeps the default (manual 28, "Exporter plug-ins"). */
#ifndef JAGE_BUILD_EXPORTER_PLUGIN_H
#define JAGE_BUILD_EXPORTER_PLUGIN_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The interface version this header describes, and the oldest a host still loads: a host offers its version, then each older one down to the oldest. */
#define JAGE_EXPORTER_PLUGIN_VERSION 2u
#define JAGE_EXPORTER_PLUGIN_OLDEST 1u
/* The module's one exported function, a JageExporterPluginEntry. */
#define JAGE_EXPORTER_PLUGIN_ENTRY "jage_exporter_plugin"

#if defined(_WIN32)
#define JAGE_EXPORTER_PLUGIN_API __declspec(dllexport)
#else
#define JAGE_EXPORTER_PLUGIN_API __attribute__((visibility("default")))
#endif

/* One call of the host into the plug-in; its answers go back through the host's functions with it. Valid during the call only. */
typedef struct JageExportCall JageExportCall;

/* Flags of a layout file. */
#define JAGE_EXPORT_FILE_EXECUTABLE 1u
#define JAGE_EXPORT_FILE_CODE_SIGNED 2u

/* What the host offers every call. Strings are UTF-8 and end with a NUL; the host copies what it is given. */
typedef struct JageExporterHost {
    uint32_t version; /* the interface version the host offers in this call */
    uint32_t size;    /* sizeof(JageExporterHost) */
    /* the call failed with this reason */
    void (*error)(JageExportCall* call, const char* text);
    /* the call's answer by name; a name given again appends to its list (property, warning, path, feature, tool, code) */
    void (*answer)(JageExportCall* call, const char* name, const char* value);
    /* a member of the build's --json, its value JSON text, and a line of the build's text output */
    void (*report)(JageExportCall* call, const char* key, const char* json);
    void (*line)(JageExportCall* call, const char* text);
    /* a layout file: added at index -1, else replacing the file at index; its bytes, or a source file copied as it is */
    int (*file)(JageExportCall* call, int64_t index, const char* path, const char* cls, const uint8_t* bytes, uint64_t size, const char* source, uint32_t flags);
    /* removes the layout file at index */
    int (*drop)(JageExportCall* call, int64_t index);
    /* one native shader library, in the order of the stages */
    void (*bytes)(JageExportCall* call, const uint8_t* data, uint64_t size);
    /* a file around the layout, written only when its bytes changed (finish_layout) */
    int (*write)(JageExportCall* call, const char* path, const uint8_t* data, uint64_t size, uint32_t flags);
    /* the engine's check of a built layout against its signed manifest, its counts and mismatches the call's report (verify) */
    int (*verify_layout)(JageExportCall* call, const char* layout, const char* public_key);
    /* a diagnostic of the build subsystem: 0 info, 1 warning, 2 error */
    void (*emit)(int severity, const char* message);
} JageExporterHost;

typedef struct JageExporterOption {
    const char* name;  /* without the dashes */
    const char* value; /* what it takes, for the usage */
} JageExporterOption;

/* The plug-in's traits and hooks. JSON arguments are objects of the members manual 28 lists for each hook. */
typedef struct JageExporterPlugin {
    uint32_t version; /* the interface version the plug-in implements, at most the host's */
    uint32_t size;    /* sizeof(JageExporterPlugin) of that version */
    const char* name;         /* --platform, runtime.json's platform */
    const char* display_name;
    const char* family;       /* desktop, mobile or console */
    int server;               /* its server builds exist */
    int host_notices;         /* a build on its own system takes the host's notices */
    int csharp_from_engine;   /* its runtime carries no C# */
    const char* library_extension; /* NULL: ".so" */
    const char* symbols_extension; /* NULL: ".so.dbg" */
    const JageExporterOption* options;
    uint32_t option_count;
    const char* const* refused; /* options refused before their value is read */
    uint32_t refused_count;
    const char* refused_reason;

    /* Exporter: answers retarget ("1"), target, limits, refused */
    void (*census)(JageExportCall* call, const char* host);
    void (*csharp_refused)(JageExportCall* call, const char* host);                          /* answers refused */
    void (*native_game_file)(JageExportCall* call);                                          /* answers path */
    int (*native_target)(JageExportCall* call, const char* game_json, const char* aot_json); /* answers project, property, key */
    void (*default_store)(JageExportCall* call);                                             /* answers store: steam or a limit in bytes */
    int (*verifies)(const char* path);
    int (*verify)(JageExportCall* call, const char* path, const char* public_key);
    int (*check_settings)(JageExportCall* call, const char* app_json);
    void (*derived_setting)(JageExportCall* call, const char* field, const char* app_json);           /* answers value */
    void (*earlier_layout)(JageExportCall* call, const char* folder, const char* entry, int directory); /* answers layout */
    int (*earlier_packaging)(const char* earlier, const char* out, const char* path);
    int (*check_rebase)(JageExportCall* call, const char* layout);
    int (*rebased)(JageExportCall* call, const char* layout, const char* build_id); /* answers warning */
    void (*host_tools)(JageExportCall* call, const char* runtime_json);              /* answers tool: {name, version, purpose} */

    /* ExportJob: one per build, from the build's input; every hook gets the job back */
    void* (*job_start)(const char* input_json);
    void (*job_end)(void* job);
    void (*job_input)(void* job, const char* input_json); /* the input completed as the build learns it (the runtime folder) */
    int (*check_options)(void* job, JageExportCall* call);
    int (*check_runtime)(void* job, JageExportCall* call);
    int (*prepare_shaders)(void* job, JageExportCall* call, int plays, const char* graphics);
    int (*open)(void* job, JageExportCall* call, const char* settings_json, const char* app_json);
    void (*layout_folder)(void* job, JageExportCall* call); /* answers path */
    int (*earlier_in_layout)(void* job);
    int (*runtime_file)(void* job, JageExportCall* call, const char* rel); /* 0 leaves it out; answers path and executable ("1") */
    int (*finish_runtime)(void* job, JageExportCall* call, const char* files_json);
    void (*module_folder)(void* job, JageExportCall* call); /* answers path */
    int (*check_module)(void* job, JageExportCall* call, const char* name);
    int (*add_code)(void* job, JageExportCall* call, const char* files_json); /* answers code: {file, folder} */
    void (*native_sdk)(void* job, JageExportCall* call);                      /* answers path */
    int (*stage_libraries)(void* job, JageExportCall* call, const uint8_t* const* sources, const uint64_t* sizes, const char* const* names, uint32_t count,
                           const char* cache); /* one bytes() per stage */
    int (*finish_shaders)(void* job, JageExportCall* call, const char* cache);
    int (*meta_files)(void* job, JageExportCall* call, const char* files_json);
    void (*notice_features)(void* job, JageExportCall* call); /* answers feature */
    void (*owned)(void* job, JageExportCall* call);           /* answers path */
    int (*reserved)(void* job, const char* path);
    int (*keep)(void* job, const char* path);
    int (*earlier_own)(void* job, const char* path, int earlier);
    int (*finish_layout)(void* job, JageExportCall* call, const char* result_json); /* answers app, executable, app_signing */
    int (*prepare_seal)(void* job, JageExportCall* call, int rebase, int changed, const char* files_json, const char* result_json);
    int (*seal)(void* job, JageExportCall* call, int rebased, int release, const char* result_json); /* answers stage, app, app_signing */
    int (*package)(void* job, JageExportCall* call, const char* result_json);                     /* answers stage, app */

    /* Version 2: this machine's findings for building here, for jage doctor; answers finding: {id, severity, summary, detail, fix} */
    void (*probe_host)(JageExportCall* call, const char* runtime_json);
} JageExporterPlugin;

/* The module's entry: its plug-in for this host, or NULL when it does not serve the host's interface version; the host then offers the next older one. */
typedef const JageExporterPlugin* (*JageExporterPluginEntry)(const JageExporterHost* host);

#ifdef __cplusplus
}
#endif
#endif
