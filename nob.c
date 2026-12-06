#define NOB_IMPLEMENTATION
#define NOB_STRIP_PREFIX
#include "nob.h"
#include "src_build/folders.h"
#include <string.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* ============================================================================
 * Build dispatcher.
 *
 *   nob            -> auto-detect the host OS and build for it
 *   nob win        -> force the Windows build (src_build/nob_win.c)
 *   nob linux      -> force the Linux build   (src_build/nob_linux.c)
 * ============================================================================ */

int main(int argc, char **argv)
{
    NOB_GO_REBUILD_URSELF_PLUS(argc, argv, "nob.h", "src_build/folders.h");

    /* Parse the target argument: "win" or "linux". Anything else falls back
     * to auto-detection based on the compiler's host target. */
    int want_win = -1; /* -1 = auto */
    int upgrade = argc > 1 && strcmp(argv[1], "upgrade") == 0;
    if (upgrade) want_win = 0;
    for (int i = 1; i < argc && !upgrade; i++) {
        if (strcmp(argv[i], "win") == 0)        want_win = 1;
        else if (strcmp(argv[i], "linux") == 0) want_win = 0;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            nob_log(INFO, "Usage: nob [win|linux|upgrade [options]]");
            nob_log(INFO, "  (no argument)  auto-detect host OS");
            nob_log(INFO, "  upgrade        build, then live-restart the running relay into the new binary");
            nob_log(INFO, "                 without closing connections (nob upgrade --help)");
            return 0;
        }
    }
    if (want_win < 0) {
#ifdef _WIN32
        want_win = 1;
#else
        want_win = 0;
#endif
        nob_log(INFO, "No target specified; auto-detected: %s",
                want_win ? "win" : "linux");
    }

    if (!nob_mkdir_if_not_exists(BUILD_FOLDER)) return 1;

    Cmd cmd = {0};
    Nob_String_Builder sb = {0};

    const char *conf_path = BUILD_FOLDER"config.h";
    int exists = file_exists(conf_path);
    if (exists < 0) return 1;
    if (exists == 0) {
        nob_log(INFO, "Generating initial %s", conf_path);
        sb_append_cstr(&sb, "#ifndef CONFIG_H_\n");
        sb_append_cstr(&sb, "#define CONFIG_H_\n");
        sb_append_cstr(&sb, "// #define FOO // Enables FOO feature\n");
        sb_append_cstr(&sb, "// #define BAR // Enables BAR feature\n");
        sb_append_cstr(&sb, "#endif // CONFIG_H_\n");
        if (!nob_write_entire_file(conf_path, sb.items, sb.count)) return 1;
        sb.count = 0;
        nob_log(INFO, "==================================");
        nob_log(INFO, "EDIT %s TO CONFIGURE YOUR BUILD!!!", conf_path);
        nob_log(INFO, "==================================");
    }

    const char *output_path = BUILD_FOLDER"nob_configed";
#ifdef _WIN32
    const char *executable_path = BUILD_FOLDER"nob_configed.exe";
#else
    const char *executable_path = output_path;
#endif
    const char *input_path = want_win ? SRC_BUILD_FOLDER"nob_win.c"
                                      : SRC_BUILD_FOLDER"nob_linux.c";
    nob_log(INFO, "Building target: %s (%s)", want_win ? "win" : "linux", input_path);

    nob_cc(&cmd);
    nob_cmd_append(&cmd, "-I.", "-I"BUILD_FOLDER, "-I"SRC_BUILD_FOLDER); // -I is usually the same across all compilers
    nob_cc_output(&cmd, output_path);
    nob_cc_inputs(&cmd, input_path);
    if (!cmd_run(&cmd)) return 1;

    if (upgrade) {
#ifdef _WIN32
        nob_log(ERROR, "nob upgrade needs POSIX signals (the live handover is Linux-only)");
        return 1;
#else
        int no_build = 0;
        for (int i = 2; i < argc; i++) if (!strcmp(argv[i], "--no-build") || !strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) no_build = 1;
        const char *tmp_main = BUILD_FOLDER"main.upgrade";
        if (!no_build) {
            unlink(tmp_main);
            setenv("NG_MAIN_OUT", tmp_main, 1);
            setenv("NG_MAIN_ONLY", "1", 1);
            cmd_append(&cmd, executable_path);
            if (!cmd_run(&cmd)) return 1;
            unsetenv("NG_MAIN_OUT"); unsetenv("NG_MAIN_ONLY");
        }
        const char *up_exe = BUILD_FOLDER"nob_upgrade";
        nob_cc(&cmd);
        nob_cmd_append(&cmd, "-I.", "-I"SRC_BUILD_FOLDER);
        nob_cc_output(&cmd, up_exe);
        nob_cc_inputs(&cmd, SRC_BUILD_FOLDER"nob_upgrade.c");
        if (!cmd_run(&cmd)) return 1;
        /* exec it: its exit status (2 refused, 3 relay gone, 4 timed out) is ours */
        char **av = (char **) calloc((size_t) argc + 4, sizeof *av);
        int k = 0;
        av[k++] = (char *) up_exe; av[k++] = (char *) "--new"; av[k++] = (char *) tmp_main;
        for (int i = 2; i < argc; i++) if (strcmp(argv[i], "--no-build")) av[k++] = argv[i];
        execv(up_exe, av);
        nob_log(ERROR, "cannot run %s: %s", up_exe, strerror(errno));
        return 1;
#endif
    }

    cmd_append(&cmd, executable_path);
    if (!cmd_run(&cmd)) return 1;

    return 0;
}
