// The Linux archive's start program. Only libc and libdl may be needed before it can name a missing library.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// A display with no desktop utilities still gets the message, using Xlib's default font.
static void window(const char *text) {
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) return;
    void *x = dlopen("libX11.so.6", RTLD_LAZY);
    if (!x || !getenv("DISPLAY")) {
        pid_t child = fork();
        if (child == 0) {
            execlp("zenity", "zenity", "--error", "--no-markup", "--title=JAGE", "--text", text, (char *)NULL);
            execlp("kdialog", "kdialog", "--error", text, (char *)NULL);
            _exit(1);
        }
        if (child > 0) waitpid(child, NULL, 0);
        return;
    }
    typedef unsigned long Id;
    typedef struct Display Display;
    typedef struct Graphics *GC;
    typedef union { int type; long pad[24]; } Event;
#define X(result, name, args) result (*name) args = dlsym(x, #name); if (!name) return
    X(Display *, XOpenDisplay, (const char *));
    X(Id, XDefaultRootWindow, (Display *));
    X(Id, XCreateSimpleWindow, (Display *, Id, int, int, unsigned, unsigned, unsigned, Id, Id));
    X(int, XStoreName, (Display *, Id, const char *));
    X(int, XSelectInput, (Display *, Id, long));
    X(int, XMapRaised, (Display *, Id));
    X(GC, XDefaultGC, (Display *, int));
    X(int, XDefaultScreen, (Display *));
    X(int, XNextEvent, (Display *, Event *));
    X(int, XDrawString, (Display *, Id, GC, int, int, const char *, int));
    X(int, XCloseDisplay, (Display *));
#undef X
    Display *d = XOpenDisplay(NULL);
    if (!d) return;
    Id w = XCreateSimpleWindow(d, XDefaultRootWindow(d), 40, 40, 680, 112, 1, 0, 0xffffff);
    XStoreName(d, w, "JAGE");
    XSelectInput(d, w, (1L << 15) | 1 | 4); // Expose, KeyPress, ButtonPress
    XMapRaised(d, w);
    GC gc = XDefaultGC(d, XDefaultScreen(d));
    for (;;) {
        Event e;
        XNextEvent(d, &e);
        if (e.type == 2 || e.type == 4) break;
        if (e.type != 12) continue;
        for (size_t i = 0; i < strlen(text); i += 100)
            XDrawString(d, w, gc, 16, 26 + (int)(i / 100) * 16, text + i, (int)strnlen(text + i, 100));
        XDrawString(d, w, gc, 16, 92, "Click or press a key to close", 29);
    }
    XCloseDisplay(d);
}

static int fail(const char *text) {
    fprintf(stderr, "%s\n", text);
    window(text);
    return 1;
}

// Desktop strings are unescaped once before the argument quotes of Exec are read.
static void desktop_path(FILE *file, const char *path, int exec) {
    for (; *path; ++path) {
        if (exec && strchr("\"$`\\", *path)) fputs("\\\\", file);
        if (exec && *path == '%') fputc('%', file);
        if (*path == '\\') fputc('\\', file);
        fputc(*path, file);
    }
}

static const char kEntry[] = "[Desktop Entry]\nType=Application\nName=JAGE\nTerminal=false\nCategories=Development;\nExec=\"";

static int desktop(const char *root) {
    const char *base = getenv("XDG_DATA_HOME");
    char path[PATH_MAX];
    int length;
    if (base && *base == '/') length = snprintf(path, sizeof path, "%s/applications", base);
    else {
        base = getenv("HOME");
        if (!base || *base != '/') return fail("JAGE needs a home folder to add the application menu entry.");
        length = snprintf(path, sizeof path, "%s/.local/share/applications", base);
    }
    if (length < 0 || (size_t)length + sizeof "/io.jage.engine.desktop" > sizeof path || strpbrk(root, "=\n\r\t"))
        return fail("Move JAGE to a shorter path without control characters or an equals sign to add the menu entry.");
    for (char *p = path + 1; ; ++p) {
        if (*p && *p != '/') continue;
        char c = *p;
        *p = 0;
        mkdir(path, 0755);
        *p = c;
        if (!c) break;
    }
    strcat(path, "/io.jage.engine.desktop");
    // An entry this program wrote, for another folder or version, is replaced; any other file of that name stays.
    char text[PATH_MAX + 128], next[PATH_MAX + 8], was[sizeof kEntry] = "";
    struct stat info;
    if (!lstat(path, &info)) {
        FILE *old = S_ISREG(info.st_mode) ? fopen(path, "r") : NULL;
        size_t got = old ? fread(was, 1, sizeof kEntry - 1, old) : 0;
        if (old) fclose(old);
        if (got != sizeof kEntry - 1 || memcmp(was, kEntry, got)) {
            snprintf(text, sizeof text, "Remove %s first, JAGE did not make this menu entry.", path);
            return fail(text);
        }
    }
    snprintf(next, sizeof next, "%s.new", path);
    unlink(next);
    FILE *file = fopen(next, "wx");
    if (!file) {
        snprintf(text, sizeof text, "JAGE cannot write %s, please check the folder's permissions.", path);
        return fail(text);
    }
    fputs(kEntry, file);
    desktop_path(file, root, 1);
    fputs("/JAGE\"\nIcon=", file);
    desktop_path(file, root, 0);
    fputs("/JAGE.png\n", file);
    int bad = ferror(file);
    if (fclose(file) || bad || rename(next, path)) {
        unlink(next);
        return fail("JAGE could not write the application menu entry.");
    }
    puts(path);
    return 0;
}

// Ask the editor's own Vulkan backend. A loader failure happens before the command can answer.
static int check(const char *program) {
    int output[2];
    if (pipe(output)) return fail("JAGE could not start the graphics check.");
    pid_t pid = fork();
    if (pid == 0) {
        close(output[0]);
        dup2(output[1], STDERR_FILENO);
        close(output[1]);
        if (!freopen("/dev/null", "w", stdout)) _exit(126);
        setenv("LC_ALL", "C", 1);
        execl(program, program, "rhi-info", "--backend", "vulkan", (char *)NULL);
        _exit(126);
    }
    close(output[1]);
    FILE *stream = fdopen(output[0], "r");
    char line[8192], issue[256] = "";
    if (stream) {
        while (fgets(line, sizeof line, stream)) {
            const char *missing = strstr(line, "error while loading shared libraries: ");
            if (missing) {
                missing += strlen("error while loading shared libraries: ");
                snprintf(issue, sizeof issue, "JAGE needs the shared library %.*s to start.", (int)strcspn(missing, ":\n"), missing);
            } else if (strstr(line, "version `") && strstr(line, "not found")) {
                const char *version = strstr(line, "version `") + 9;
                snprintf(issue, sizeof issue, "JAGE needs a system library with %.*s to start.", (int)strcspn(version, "'\n"), version);
            } else if (strstr(line, "no Vulkan loader")) {
                strcpy(issue, "JAGE needs the Vulkan loader libvulkan.so.1 and a Vulkan 1.3 graphics driver.");
            }
        }
        fclose(stream);
    } else close(output[0]);
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) == 126)
        return fail("JAGE could not run engine/bin/jage, please unpack the archive again.");
    if (WEXITSTATUS(status) == 0) return 0;
    if (WEXITSTATUS(status) == 86) return fail("JAGE needs an x86-64-v3 processor with AVX2.");
    return fail(*issue ? issue : "JAGE needs a Vulkan 1.3 driver for your graphics card.");
}

int main(int argc, char **argv) {
    char root[PATH_MAX], program[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", root, sizeof root);
    if (length <= 0 || (size_t)length >= sizeof root) return fail("JAGE cannot find its own folder.");
    root[length] = 0;
    *strrchr(root, '/') = 0;
    if (argc == 2 && !strcmp(argv[1], "--install-desktop")) return desktop(root);
    if (snprintf(program, sizeof program, "%s/engine/bin/jage", root) >= (int)sizeof program || access(program, X_OK))
        return fail("Keep JAGE and the engine folder together and allow engine/bin/jage to run.");
    if (check(program)) return 1;
    if (getenv("DISPLAY") && !dlopen("libX11.so.6", RTLD_LAZY)) return fail("JAGE needs libX11.so.6 to open a window.");
    char **args = calloc((size_t)argc + 2, sizeof *args);
    if (!args) return fail("JAGE needs more memory to start.");
    args[0] = program;
    args[1] = "editor";
    for (int i = 1; i < argc; ++i) args[i + 1] = argv[i];
    execv(program, args);
    return fail("JAGE cannot start engine/bin/jage, please unpack the archive again.");
}
