#define NOB_IMPLEMENTATION
#define NOB_STRIP_PREFIX
#include "nob.h"
#include "config.h"
#include "folders.h"

/* Windows build target.
 *
 * The relay transport is ngws (src/net/ngws) on top of vendored uSockets, built
 * with its epoll backend. A native Windows build of the relay would need
 * uSockets' libuv backend, which is not vendored (we keep zero outside
 * runtime deps), so the relay itself is unsupported for now: build it under
 * WSL2 / Linux with `./nob linux` (src_build/nob_linux.c).
 *
 * What this target does build is the portable vendored TLS library
 * (BearSSL, thirdparty/bearssl) into build/obj_win/libbearssl.(a|lib), so
 * the Windows path stays exercised for the parts that are portable.
 *   MSVC (cl/lib) when nob itself was built with MSVC;
 *   otherwise a GCC-compatible compiler: $CC (default "cc"; e.g. mingw-w64
 *   gcc, clang, or "zig cc -target x86_64-windows-gnu" for a cross build)
 *   and $AR (default "ar"). */
#include "bearssl_sources.h"
static const char *const BEARSSL_VENDOR[] = { BEARSSL_SOURCES };
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void split_append(Cmd *cmd, const char *env, const char *dflt)
{
    const char *v = getenv(env);
    if (!v || !*v) v = dflt;
    String_View sv = sv_from_cstr(v);
    while (sv.count > 0) {
        sv = sv_trim_left(sv);
        String_View w = sv_chop_by_delim(&sv, ' ');
        if (w.count) cmd_append(cmd, temp_sv_to_cstr(w));
    }
}

int main(void)
{
    const char *dir = BUILD_FOLDER"obj_win";
    const char *bdir = BUILD_FOLDER"obj_win/bearssl";
    if (!mkdir_if_not_exists(dir) || !mkdir_if_not_exists(bdir)) return 1;
#ifdef _MSC_VER
    const char *lib = BUILD_FOLDER"obj_win/bearssl.lib";
    const char *ext = "obj";
#else
    const char *lib = BUILD_FOLDER"obj_win/libbearssl.a";
    const char *ext = "o";
#endif
    Cmd cmd = {0}, ar = {0};
    Procs procs = {0};
#ifdef _MSC_VER
    cmd_append(&ar, "lib", "/nologo", temp_sprintf("/OUT:%s", lib));
#else
    split_append(&ar, "AR", "ar");
    cmd_append(&ar, "rcs", lib);
#endif
    bool changed = !file_exists(lib);
    for (size_t i = 0; i < COUNT(BEARSSL_VENDOR); i++) {
        const char *base = path_name(BEARSSL_VENDOR[i]);
        const char *obj = temp_sprintf("%s/%.*s.%s", bdir, (int) (strlen(base) - 2), base, ext);
        cmd_append(&ar, obj);
        if (needs_rebuild1(obj, BEARSSL_VENDOR[i]) == 0) continue;
        changed = true;
        cmd.count = 0;
#ifdef _MSC_VER
        cmd_append(&cmd, "cl", "/nologo", "/O2", "/c",
                   "/I"THIRD_PARTY_FOLDER"bearssl/inc", "/I"THIRD_PARTY_FOLDER"bearssl/src",
                   BEARSSL_VENDOR[i], temp_sprintf("/Fo%s", obj));
#else
        split_append(&cmd, "CC", "cc");
        cmd_append(&cmd, "-O2", "-std=gnu99",
                   "-I"THIRD_PARTY_FOLDER"bearssl/inc", "-I"THIRD_PARTY_FOLDER"bearssl/src",
                   "-c", BEARSSL_VENDOR[i], "-o", obj);
#endif
        if (!cmd_run(&cmd, .async = &procs, .max_procs = 8)) return 1;
    }
    if (!procs_flush(&procs)) return 1;
    if (changed) {
        delete_file(lib);
        if (!cmd_run(&ar)) return 1;
    }
    nob_log(INFO, "built %s (BearSSL 0.6, %zu units)", lib, COUNT(BEARSSL_VENDOR));
    nob_log(ERROR, "Windows build of the relay is not supported (ngws uses the uSockets "
                   "epoll backend). Build on Linux or WSL2: ./nob linux");
    return 1;
}
