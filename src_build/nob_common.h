#ifndef NOB_COMMON_H_
#define NOB_COMMON_H_

/* Shared nob hot-reload/supervisor helpers.
 *
 * nob_win.c and nob_linux.c include this file so watch logic, NIP discovery,
 * debounce/retry, and core source lists stay identical across targets.
 * Platform files keep only: compiler flags, OS libs, .dll/.so names,
 * nhr_windows.c vs nhr_posix.c, and the supervisor loop timing.
 *
 * Drop-in NIP model: every src/nips/*.c except nip_template.c is a
 * self-registering capability provider. Adding/removing/changing a file
 * triggers a module-only rebuild; the host keeps sockets/SQLite/subs alive.
 */

#include <string.h>
#include <sys/stat.h>
#include <signal.h>

/* Exit code 77 means "skip" (not a failure). The runner prints
 * "SKIP <suite>: <reason>" and counts skips separately in the summary. */
#define NOB_TEST_SKIP_EXIT_CODE 77

/* Result of running a single test suite. */
typedef struct {
    int exit_code;          /* Raw process exit code */
    bool skipped;           /* True if exit_code == NOB_TEST_SKIP_EXIT_CODE */
    char *skip_reason;      /* First stdout line starting with "SKIP: ", or NULL */
    Nob_String_Builder stdout_buf;  /* Full stdout for parsing */
} Nob_Test_Result;

/* Run a test command and capture its exit code and stdout.
 * Returns true if the process was started and waited on (even if it failed).
 * The caller must free result->stdout_buf.items and result->skip_reason. */
static bool nob_run_test_with_result(const char *label, const char *const *argv,
                                     size_t argc, Nob_Test_Result *result) {
    Cmd cmd = {0};
    Nob_Procs procs = {0};
    char *stdout_path = NULL;
    size_t i;

    memset(result, 0, sizeof(*result));
    result->exit_code = -1;
    result->skipped = false;
    result->skip_reason = NULL;

    nob_log(INFO, "TEST run: %s", label);

    for (i = 0; i < argc; i++) nob_cmd_append(&cmd, argv[i]);

    /* Capture stdout to a temp file so we can extract the skip reason. */
    stdout_path = nob_temp_sprintf("%s/test_stdout_%zu.txt", nob_get_current_dir_temp(), nob_nanos_since_unspecified_epoch());

    /* Start the process with stdout/stderr redirected. */
    Nob_Cmd_Opt opt = {0};
    opt.async = &procs;
    opt.stdout_path = stdout_path;
    opt.stderr_path = stdout_path;
    if (!nob_cmd_run_opt(&cmd, opt)) {
        nob_log(ERROR, "TEST could not start: %s", label);
        return false;
    }

    /* Wait for the process and get the actual exit code. */
    if (procs.count == 0) {
        nob_log(ERROR, "TEST: no process started for %s", label);
        nob_delete_file(stdout_path);
        return false;
    }
    result->exit_code = nob_proc_wait_exit_code(procs.items[0]);
    procs.count = 0;

    /* On Windows, the child process may still hold the file handle briefly
     * after exit. Give it a moment to fully release. */
    nob_sleep_ms(50);

    /* Read the captured stdout. */
    if (!nob_read_entire_file(stdout_path, &result->stdout_buf)) {
        nob_log(ERROR, "TEST failed to read stdout: %s", label);
        nob_delete_file(stdout_path);
        return false;
    }
    nob_delete_file(stdout_path);

    /* Check if this is a skip (exit code 77) and extract the reason. */
    if (result->exit_code == NOB_TEST_SKIP_EXIT_CODE) {
        result->skipped = true;
        const char *stdout_str = result->stdout_buf.items;
        const char *skip_line = strstr(stdout_str, "SKIP: ");
        if (skip_line) {
            /* Find the end of the line. */
            const char *line_end = strchr(skip_line, '\n');
            size_t line_len = line_end ? (size_t)(line_end - skip_line) : strlen(skip_line);
            if (line_len > 6) {  /* "SKIP: " is 6 chars */
                result->skip_reason = nob_temp_strndup(skip_line + 6, line_len - 6);
            }
        }
    }

    return true;
}

static bool nob_add_nip_sources(Cmd *cmd) {
    const char *nips_dir = SRC_FOLDER"nips/";
    File_Paths nips = {0};
    if (!read_entire_dir(nips_dir, &nips)) {
        nob_log(ERROR, "Could not list NIP sources in %s", nips_dir);
        return false;
    }
    for (size_t i = 0; i < nips.count; i++) {
        const char *name = path_name(nips.items[i]);
        size_t len = strlen(name);
        if (len < 3 || strcmp(name + len - 2, ".c") != 0 ||
            strcmp(name, "nip_template.c") == 0) continue;
        nob_cmd_append(cmd, nob_temp_sprintf("%s%s", nips_dir, name));
    }
    free(nips.items);
    return true;
}

static bool nob_watched_file_changed(const char *path, struct stat *stamp) {
    struct stat current;
    if (stat(path, &current) != 0) {
        if (stamp->st_mtime != 0 || stamp->st_size != 0) {
            memset(stamp, 0, sizeof(*stamp));
            return true;
        }
        return false;
    }
    if (stamp->st_mtime != current.st_mtime || stamp->st_size != current.st_size) {
        *stamp = current;
        return true;
    }
    return false;
}

static bool nob_is_nip_build_input(const char *name) {
    size_t length = strlen(name);
    return length > 2 &&
           (strcmp(name + length - 2, ".c") == 0 ||
            strcmp(name + length - 2, ".h") == 0) &&
           strcmp(name, "nip_template.c") != 0;
}

static bool nob_read_nip_build_inputs(File_Paths *files) {
    if (!read_entire_dir(SRC_FOLDER"nips/", files)) return false;
    size_t output = 0;
    for (size_t index = 0; index < files->count; index++) {
        const char *name = path_name(files->items[index]);
        if (nob_is_nip_build_input(name)) files->items[output++] = files->items[index];
    }
    files->count = output;
    return true;
}

static bool nob_watched_inputs_changed(const char **paths, struct stat *stamps,
                                       size_t count) {
    bool changed = false;
    for (size_t index = 0; index < count; index++)
        changed |= nob_watched_file_changed(paths[index], &stamps[index]);
    return changed;
}

static volatile sig_atomic_t nob_stop_requested;

static void nob_handle_stop_signal(int signal_number) {
    (void)signal_number;
    nob_stop_requested = 1;
}

/* Platform deltas (the ONLY per-target differences). nob_win.c and
 * nob_linux.c are thin shims; all build + supervisor logic below is shared. */
#ifdef _WIN32
#define NOB_OS_MODULE_NEXT "build/nostrogotho.next.dll"
#define NOB_OS_MODULE_PUBLISHED BUILD_FOLDER"nostrogotho.dll"
#define NOB_OS_HOST_EXE BUILD_FOLDER"main.exe"
#define NOB_OS_NHR_SRC SRC_FOLDER"nhr_windows.c"
/* MG_ENABLE_POLL=1 selects WSAPoll over select() in mg_iotest. Winsock
 * fd_set defaults to FD_SETSIZE=64 entries: past ~63 connections new
 * handshakes are never polled and stall. Linux is unaffected (epoll). */
#define NOB_OS_EXTRA_DEFINES "-DSECP256K1_STATIC", "-DMG_ENABLE_POLL=1"
#define NOB_OS_MODULE_FLAGS "-shared", "-Wl,--export-all-symbols"
#define NOB_OS_LIBS "-lbcrypt", "-lws2_32", "-lwinpthread"
/* Stacktraces need symbols + frame pointers + CRASH_DEBUG.
 * Release omits CRASH_DEBUG (compiles to nothing). */
#define NOB_OS_DEBUG_FLAGS "-g", "-Og", "-fno-omit-frame-pointer", "-DCRASH_DEBUG"
#else
#define NOB_OS_MODULE_NEXT "build/nostrogotho.next.so"
#define NOB_OS_MODULE_PUBLISHED BUILD_FOLDER"nostrogotho.so"
#define NOB_OS_HOST_EXE BUILD_FOLDER"main"
#define NOB_OS_NHR_SRC SRC_FOLDER"nhr_posix.c"
#define NOB_OS_EXTRA_DEFINES "-D_GNU_SOURCE"
#define NOB_OS_MODULE_FLAGS "-fPIC", "-fvisibility=hidden", "-shared"
#define NOB_OS_LIBS "-lpthread", "-lm", "-ldl"
/* addr2line needs -g; FP walk needs -fno-omit-frame-pointer; dladdr needs -rdynamic. */
#define NOB_OS_DEBUG_FLAGS "-g", "-Og", "-fno-omit-frame-pointer", "-rdynamic", "-DCRASH_DEBUG"
#endif

/* Core sources shared by every artifact. Policy layer removed: relay.c owns
 * the EVENT/REQ pipeline directly (policy/ was dead code). */
#define NOB_SECP_DEFINES \
    "-DSECP256K1_STATIC", \
    "-DENABLE_MODULE_ECDH=1", "-DENABLE_MODULE_EXTRAKEYS=1", \
    "-DENABLE_MODULE_SCHNORRSIG=1", "-DENABLE_MODULE_MUSIG=1", \
    "-DENABLE_MODULE_ELLSWIFT=1", "-DENABLE_MODULE_SILENTPAYMENTS=1", \
    "-DENABLE_MODULE_RECOVERY=1", "-DECMULT_WINDOW_SIZE=15", \
    "-DCOMB_BLOCKS=43", "-DCOMB_TEETH=6"

#define NOB_THIRD_PARTY_SOURCES \
    THIRD_PARTY_FOLDER"sqlite3.c", THIRD_PARTY_FOLDER"mongoose/mongoose.c", \
    THIRD_PARTY_FOLDER"secp256k1/src/secp256k1.c", \
    THIRD_PARTY_FOLDER"secp256k1/src/precomputed_ecmult.c", \
    THIRD_PARTY_FOLDER"secp256k1/src/precomputed_ecmult_gen.c"

/* Module = capabilities + stateless helpers. Host owns relay.c
 * (event loop, dispatch), storage.c, nhr.c — never compiled into the module
 * so a reload swaps only behavior, never sockets/SQLite/subs. */
#define NOB_MODULE_SOURCES \
    SRC_FOLDER"nhr_module.c", \
    SRC_FOLDER"crypto.c", \
    SRC_FOLDER"json_util.c", SRC_FOLDER"nostrogotho.c", \
    SRC_FOLDER"log.c", \
    SRC_FOLDER"relay/connection_session.c", \
    SRC_FOLDER"relay/config.c", \
    SRC_FOLDER"subscriptions/subscription_manager.c", \
    SRC_FOLDER"protocol/protocol.c", \
    SRC_FOLDER"protocol/parser.c", \
    SRC_FOLDER"protocol/tag_iter.c", \
    SRC_FOLDER"protocol/event_tags.c"

#define NOB_HOST_SOURCES \
    SRC_FOLDER"main.c", SRC_FOLDER"crypto.c", \
    SRC_FOLDER"storage.c", \
    SRC_FOLDER"event_cache.c", \
    SRC_FOLDER"nostrogotho.c", SRC_FOLDER"json_util.c", \
    SRC_FOLDER"log.c", \
    SRC_FOLDER"relay/relay.c", SRC_FOLDER"relay/connection_session.c", \
    SRC_FOLDER"relay/config.c", SRC_FOLDER"relay/config_file.c", \
    SRC_FOLDER"runtime/validation_pool.c", \
    SRC_FOLDER"runtime/fanout_worker.c", \
    SRC_FOLDER"runtime/writer.c", \
    SRC_FOLDER"runtime/crash.c", \
    SRC_FOLDER"subscriptions/subscription_manager.c", \
    SRC_FOLDER"protocol/protocol.c", \
    SRC_FOLDER"protocol/parser.c", \
    SRC_FOLDER"protocol/tag_iter.c", \
    SRC_FOLDER"protocol/event_tags.c"
/* NIP sources (registry + one nipXX.c per NIP) always come from the
 * nob_add_nip_sources() glob — never listed explicitly, or they link twice.
 * Exception: the hot-reload host links ONLY the registry (implementations
 * live in the DLL), so hot builds append nips/nip_capability.c explicitly. */

/* Files watched for module rebuilds: module inputs + registry.
 * NIP add/remove/change detected via directory scan in the supervisor loop. */
#define NOB_WATCH_PATHS \
    SRC_FOLDER"nhr_module.c", SRC_FOLDER"nhr.h", SRC_FOLDER"nhr_module.h", \
    SRC_FOLDER"crypto.h", SRC_FOLDER"storage.h", \
    SRC_FOLDER"event_cache.h", SRC_FOLDER"event_cache.c", \
    SRC_FOLDER"json_util.c", SRC_FOLDER"json_util.h", \
    SRC_FOLDER"nostrogotho.c", SRC_FOLDER"nostrogotho.h", \
    SRC_FOLDER"relay/relay.h", SRC_FOLDER"relay/relay.c", \
    SRC_FOLDER"relay/connection_session.h", SRC_FOLDER"relay/connection_session.c", \
    SRC_FOLDER"relay/config.h", SRC_FOLDER"relay/config.c", \
    SRC_FOLDER"subscriptions/subscription_manager.h", SRC_FOLDER"subscriptions/subscription_manager.c", \
    SRC_FOLDER"protocol/protocol.h", SRC_FOLDER"protocol/protocol.c", \
    SRC_FOLDER"protocol/parser.h", SRC_FOLDER"protocol/parser.c", \
    SRC_FOLDER"protocol/tag_iter.h", SRC_FOLDER"protocol/tag_iter.c", \
    SRC_FOLDER"protocol/event_tags.h", SRC_FOLDER"protocol/event_tags.c", \
    SRC_FOLDER"nips/nip_capability.h", SRC_FOLDER"nips/nip_capability.c"

/* Build the reloadable module under a staging name, then atomically publish.
 * A failed compile never touches the last good artifact. */
static bool nob_build_module(void) {
    Cmd cmd = {0};
    nob_cc(&cmd);
    nob_cc_flags(&cmd);
    nob_cmd_append(&cmd, "-std=c99", NOB_OS_EXTRA_DEFINES, NOB_SECP_DEFINES,
                   NOB_OS_DEBUG_FLAGS,
                   "-DNHR_BUILD_MODULE", "-DNHR_DYNAMIC_MODULE",
                   NOB_OS_MODULE_FLAGS,
                   "-I"BUILD_FOLDER, "-I.", "-I"SRC_FOLDER, "-I"SRC_FOLDER"nips",
                   "-I"THIRD_PARTY_FOLDER, "-I"THIRD_PARTY_FOLDER"mongoose",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/include",
                   "-I"THIRD_PARTY_FOLDER"secp256k1",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/src",
                   "-o", NOB_OS_MODULE_NEXT,
                   NOB_MODULE_SOURCES, NOB_THIRD_PARTY_SOURCES);
    if (!nob_add_nip_sources(&cmd)) return false;
#ifdef _WIN32
    nob_cmd_append(&cmd, "-lbcrypt", "-lws2_32", "-lwinpthread");
#else
    nob_cmd_append(&cmd, "-lpthread", "-lm");
#endif
    if (!cmd_run(&cmd)) return false;
    if (!nob_rename(NOB_OS_MODULE_NEXT, NOB_OS_MODULE_PUBLISHED)) {
        nob_log(ERROR, "Could not atomically publish hot-reload module");
        return false;
    }
    return true;
}

/* Build the permanent host. Hot hosts link no NIP implementations:
 * capabilities come from the module. Monolithic hosts glob them in. */
static bool nob_build_host(bool dynamic_module) {
    Cmd cmd = {0};
    nob_cc(&cmd);
    nob_cc_flags(&cmd);
    nob_cmd_append(&cmd, "-std=c99", NOB_OS_EXTRA_DEFINES, NOB_SECP_DEFINES,
                   NOB_OS_DEBUG_FLAGS,
                   dynamic_module ? "-DNHR_DYNAMIC_MODULE" : "-DNHR_STATIC_MODULE",
                   "-I"BUILD_FOLDER, "-I.", "-I"SRC_FOLDER, "-I"SRC_FOLDER"nips",
                   "-I"THIRD_PARTY_FOLDER, "-I"THIRD_PARTY_FOLDER"mongoose",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/include",
                   "-I"THIRD_PARTY_FOLDER"secp256k1",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/src");
    nob_cc_output(&cmd, NOB_OS_HOST_EXE);
    nob_cc_inputs(&cmd, NOB_HOST_SOURCES, SRC_FOLDER"nhr.c", NOB_OS_NHR_SRC,
                  NOB_THIRD_PARTY_SOURCES);
    if (dynamic_module) {
        /* Hot-reload host: link registry explicitly.
         * NIP implementations live in the DLL, so we don't glob them. */
        nob_cmd_append(&cmd, SRC_FOLDER"nips/nip_capability.c");
    } else {
        /* Monolithic host: glob all NIP sources. */
        if (!nob_add_nip_sources(&cmd)) return false;
    }
    nob_cmd_append(&cmd, NOB_OS_LIBS);
    return cmd_run(&cmd);
}

/* Phase 3: ASan+UBSan build (Linux only; not supported on MinGW).
 * Flags: -fsanitize=address,undefined -g -fno-omit-frame-pointer.
 * Plus -Wall -Wextra (via nob_cc_flags) + -fanalyzer for static analysis. */
static bool nob_build_asan(void) {
#ifdef _WIN32
    nob_log(ERROR, "ASan: -fsanitize=address,undefined not supported on MinGW; use Linux gcc");
    return false;
#else
    Cmd cmd = {0};
    nob_cc(&cmd);
    nob_cc_flags(&cmd);
    nob_cmd_append(&cmd, "-std=c99", NOB_OS_EXTRA_DEFINES, NOB_SECP_DEFINES,
                   "-g", "-Og", "-fno-omit-frame-pointer", "-rdynamic",
                   "-DCRASH_DEBUG",
                   "-DNHR_STATIC_MODULE",
                   "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                   "-fanalyzer",
                   "-I"BUILD_FOLDER, "-I.", "-I"SRC_FOLDER, "-I"SRC_FOLDER"nips",
                   "-I"THIRD_PARTY_FOLDER, "-I"THIRD_PARTY_FOLDER"mongoose",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/include",
                   "-I"THIRD_PARTY_FOLDER"secp256k1",
                   "-I"THIRD_PARTY_FOLDER"secp256k1/src");
    nob_cc_output(&cmd, BUILD_FOLDER"main_asan");
    nob_cc_inputs(&cmd, NOB_HOST_SOURCES, SRC_FOLDER"nhr.c", NOB_OS_NHR_SRC,
                  NOB_THIRD_PARTY_SOURCES);
    if (!nob_add_nip_sources(&cmd)) return false;
    nob_cmd_append(&cmd, NOB_OS_LIBS);
    return cmd_run(&cmd);
#endif
}

static void nob_refresh_nip_stamps(File_Paths *watched_nips, struct stat **nip_stamps) {
    free(watched_nips->items);
    free(*nip_stamps);
    memset(watched_nips, 0, sizeof(*watched_nips));
    *nip_stamps = NULL;
    if (!nob_read_nip_build_inputs(watched_nips)) return;
    *nip_stamps = (struct stat *)calloc(watched_nips->count ? watched_nips->count : 1,
                                        sizeof(**nip_stamps));
    if (!*nip_stamps) return;
    for (size_t i = 0; i < watched_nips->count; i++)
        (void)stat(nob_temp_sprintf("%s%s", SRC_FOLDER"nips/",
                                    path_name(watched_nips->items[i])),
                   &(*nip_stamps)[i]);
}

/* Start (or restart) the hot-reload host child. Relay args are argv[2..]
 * (argv[0] is the supervisor binary, argv[1] is "-hr"). The child inherits
 * the supervisor's stdout/stderr, so crash stack traces printed by the
 * host appear in the same terminal as nob debug logs. */
static Nob_Proc nob_start_hot_host(int argc, char **argv) {
    Cmd cmd = {0};
    nob_cmd_append(&cmd, NOB_OS_HOST_EXE, "--hot-reload", "--module",
                   NOB_OS_MODULE_PUBLISHED);
    for (int i = 2; i < argc; i++) nob_cmd_append(&cmd, argv[i]);
    return nob_cmd_start(&cmd);
}

/* Classify a dead host: 1 = clean exit (stop supervisor), 0 = crashed and
 * successfully restarted (keep watching), -1 = stop requested or restart
 * failed (terminate supervisor with an error unless stopped).
 * The host prints its own stacktrace to stderr (inherited), so it appears
 * in the same terminal as nob logs. */
static int nob_handle_hot_host_exit(Nob_Proc *host, int status, int argc,
                                    char **argv, unsigned *crash_restarts,
                                    uint64_t *host_start_nanos) {
    if (status == 1) return 1;
    if (nob_stop_requested) return -1;
    {
        uint64_t now = nob_nanos_since_unspecified_epoch();
        if (now - *host_start_nanos > (uint64_t)10 * (uint64_t)NOB_NANOS_PER_SEC)
            *crash_restarts = 0;
        (*crash_restarts)++;
        nob_log(ERROR, "NHR: host process crashed; stack trace above (if any). Restarting (attempt %u)...",
                *crash_restarts);
        {
            unsigned wait_ms = *crash_restarts > 6 ? 3000 : 500 * *crash_restarts;
            for (unsigned waited = 0; waited < wait_ms && !nob_stop_requested; waited += 100)
                nob_sleep_ms(100);
        }
        if (nob_stop_requested) return -1;
        *host = nob_start_hot_host(argc, argv);
        if (*host == NOB_INVALID_PROC) {
            nob_log(ERROR, "NHR: could not restart host after crash");
            return -1;
        }
        *host_start_nanos = nob_nanos_since_unspecified_epoch();
        nob_log(INFO, "NHR: host restarted after crash (attempt %u)", *crash_restarts);
        return 0;
    }
}

/* Hot supervisor: build host+module, run the host, rebuild module-only on
 * source change. Relay args after `-hr` are forwarded to the host.
 * If the host crashes (non-zero exit / signal death), the supervisor logs
 * the event and restarts it instead of exiting, so a segfault in the relay
 * or in freshly reloaded module code does not kill the dev session. A
 * clean host exit (status 0) still stops the supervisor. Ctrl-C stops and
 * reaps the child. */
static int nob_run_hot_supervisor(int argc, char **argv) {
    nob_stop_requested = 0;
    signal(SIGINT, nob_handle_stop_signal);
    signal(SIGTERM, nob_handle_stop_signal);
    if (!nob_build_module()) return nob_stop_requested ? 0 : 1;
    if (nob_stop_requested) return 0;
    if (!nob_build_host(true)) return nob_stop_requested ? 0 : 1;
    if (nob_stop_requested) return 0;

    Nob_Proc host = nob_start_hot_host(argc, argv);
    if (host == NOB_INVALID_PROC) return 1;
    uint64_t host_start_nanos = nob_nanos_since_unspecified_epoch();
    unsigned crash_restarts = 0;

    File_Paths previous = {0};
    if (!nob_read_nip_build_inputs(&previous)) {
        nob_proc_terminate(host);
        return 1;
    }
    const char *watch_paths[] = { NOB_WATCH_PATHS };
    struct stat stamps[sizeof(watch_paths) / sizeof(watch_paths[0])];
    memset(stamps, 0, sizeof(stamps));
    for (size_t i = 0; i < sizeof(watch_paths) / sizeof(watch_paths[0]); i++)
        (void)stat(watch_paths[i], &stamps[i]);
    File_Paths watched_nips = {0};
    struct stat *nip_stamps = NULL;
    nob_refresh_nip_stamps(&watched_nips, &nip_stamps);
    if (!nip_stamps) {
        free(previous.items);
        free(watched_nips.items);
        nob_proc_terminate(host);
        return 1;
    }
    bool retry_build = false;
    while (!nob_stop_requested) {
        int status = nob_proc_poll(host);
        if (status != 0) {
            int action = nob_handle_hot_host_exit(&host, status, argc, argv,
                                                 &crash_restarts,
                                                 &host_start_nanos);
            if (action == 1) {
                free(previous.items); free(watched_nips.items); free(nip_stamps);
                return 0;
            }
            if (action == -1) {
                free(previous.items); free(watched_nips.items); free(nip_stamps);
                return nob_stop_requested ? 0 : 1;
            }
            continue;
        }
        File_Paths current = {0};
        if (!nob_read_nip_build_inputs(&current)) {
            free(previous.items);
            nob_proc_terminate(host);
            free(watched_nips.items); free(nip_stamps);
            return 1;
        }
        bool changed = retry_build || current.count != previous.count;
        for (size_t i = 0; !changed && i < current.count; i++) {
            bool found = false;
            for (size_t j = 0; j < previous.count; j++) {
                if (strcmp(path_name(current.items[i]), path_name(previous.items[j])) == 0) { found = true; break; }
            }
            if (!found) changed = true;
        }
        changed |= nob_watched_inputs_changed(watch_paths, stamps,
                                              sizeof(watch_paths) / sizeof(watch_paths[0]));
        if (!changed) {
            for (size_t i = 0; i < current.count; i++) {
                const char *current_name = path_name(current.items[i]);
                const char *current_path = nob_temp_sprintf("%s%s", SRC_FOLDER"nips/", current_name);
                bool found = false;
                for (size_t j = 0; j < watched_nips.count; j++) {
                    if (strcmp(current_name, path_name(watched_nips.items[j])) == 0) {
                        found = true;
                        if (nob_watched_file_changed(current_path, &nip_stamps[j])) changed = true;
                        break;
                    }
                }
                if (!found || changed) { changed = true; break; }
            }
        }
        if (changed) {
            for (int debounce = 0; debounce < 3 && !nob_stop_requested; debounce++) {
                nob_sleep_ms(100);
                bool moved = nob_watched_inputs_changed(watch_paths, stamps,
                                                        sizeof(watch_paths) / sizeof(watch_paths[0]));
                for (size_t i = 0; i < current.count && !moved; i++) {
                    const char *current_path = nob_temp_sprintf("%s%s", SRC_FOLDER"nips/",
                                                                path_name(current.items[i]));
                    for (size_t j = 0; j < watched_nips.count; j++) {
                        if (strcmp(path_name(current.items[i]), path_name(watched_nips.items[j])) == 0) {
                            moved |= nob_watched_file_changed(current_path, &nip_stamps[j]);
                            break;
                        }
                    }
                }
                if (!moved) break;
            }
            if (nob_stop_requested) { free(current.items); break; }
            if (!nob_build_module()) {
                nob_log(WARNING, "NHR: module build failed; keeping active image and retrying");
                retry_build = true;
                free(current.items);
            } else {
                free(previous.items);
                previous = current;
                nob_refresh_nip_stamps(&watched_nips, &nip_stamps);
                if (!nip_stamps) {
                    free(previous.items);
                    nob_proc_terminate(host);
                    return 1;
                }
                retry_build = false;
            }
            if (nob_stop_requested) break;
        } else free(current.items);
        for (int tick = 0; tick < (retry_build ? 10 : 4) && !nob_stop_requested; tick++) {
            status = nob_proc_poll(host);
            if (status != 0) {
                int action = nob_handle_hot_host_exit(&host, status, argc, argv,
                                                     &crash_restarts,
                                                     &host_start_nanos);
                if (action == 1) {
                    free(watched_nips.items); free(nip_stamps); free(previous.items);
                    return 0;
                }
                if (action == -1) {
                    free(watched_nips.items); free(nip_stamps); free(previous.items);
                    return nob_stop_requested ? 0 : 1;
                }
                break;
            }
            nob_sleep_ms(100);
        }
    }
    free(previous.items);
    free(watched_nips.items);
    free(nip_stamps);
    nob_log(INFO, "NHR: stopping relay child");
    return nob_proc_terminate(host) ? 0 : 1;
}

/* ============================================================================
 * Unit / integration tests (tests/test_*.c).
 *
 * Each test compiles to build/test_<name>(.exe) with the same flags the
 * relay itself uses, then runs; the target fails if any test binary
 * exits nonzero. Source lists live here (never globbed) so every test
 * links exactly what it needs:
 *   test_crypto          crypto.c + nip26 + registry + nostr/json/mongoose
 *                        + secp256k1 (signs in-test, verifies via crypto.c)
 *   test_json_fuzz       json_util + nostrogotho + mongoose (deterministic
 *                        structured fuzz, fixed seed unless argv overrides)
 *   test_nip_composition nip_capability.c only (mock conflicting policies)
 *   test_hotreload       platform loader + nip_capability.c; the test itself
 *                        compiles/lapses two module generations at runtime
 * ============================================================================ */

#ifdef _WIN32
#define NOB_TEST_EXE(name) BUILD_FOLDER name ".exe"
#define NOB_TEST_NHR_PLATFORM SRC_FOLDER"nhr_windows.c"
#else
#define NOB_TEST_EXE(name) BUILD_FOLDER name
#define NOB_TEST_NHR_PLATFORM SRC_FOLDER"nhr_posix.c"
#endif

#define NOB_TEST_INCLUDES \
    "-I"BUILD_FOLDER, "-I.", "-I"SRC_FOLDER, "-I"SRC_FOLDER"nips", \
    "-I"THIRD_PARTY_FOLDER, "-I"THIRD_PARTY_FOLDER"mongoose", \
    "-I"THIRD_PARTY_FOLDER"secp256k1/include", \
    "-I"THIRD_PARTY_FOLDER"secp256k1", \
    "-I"THIRD_PARTY_FOLDER"secp256k1/src"

#define NOB_TEST_SECP_SOURCES \
    THIRD_PARTY_FOLDER"secp256k1/src/secp256k1.c", \
    THIRD_PARTY_FOLDER"secp256k1/src/precomputed_ecmult.c", \
    THIRD_PARTY_FOLDER"secp256k1/src/precomputed_ecmult_gen.c"

/* Shared test seams. Every C test binary is compiled with NOSTRO_TEST and
 * with tests/test_seams.h force-included, and links tests/test_seams.c, so
 * a test can count live allocations and inject allocation failures. No
 * production target defines NOSTRO_TEST or links the seam source. */
#define NOB_TEST_SEAM_SOURCE "tests/test_seams.c"

static bool nob_build_one_test(const char *test_src, const char *exe,
                               const char *const *sources, size_t source_count,
                               bool need_secp) {
    Cmd cmd = {0};
    size_t i;
    bool has_seams = false;
    nob_cc(&cmd);
    nob_cc_flags(&cmd);
    nob_cmd_append(&cmd, "-std=c99", NOB_OS_EXTRA_DEFINES, NOB_OS_DEBUG_FLAGS,
                   "-DNOSTRO_TEST", "-include", "tests/test_seams.h");
    if (need_secp) nob_cmd_append(&cmd, NOB_SECP_DEFINES);
    nob_cmd_append(&cmd, NOB_TEST_INCLUDES, "-o", exe, test_src);
    for (i = 0; i < source_count; i++) {
        if (strcmp(sources[i], NOB_TEST_SEAM_SOURCE) == 0) has_seams = true;
        nob_cmd_append(&cmd, sources[i]);
    }
    /* The seam source is listed in every test row; a caller that does not
     * list it still gets it linked. */
    if (!has_seams) nob_cmd_append(&cmd, NOB_TEST_SEAM_SOURCE);
    if (need_secp) nob_cmd_append(&cmd, NOB_TEST_SECP_SOURCES);
    nob_cmd_append(&cmd, NOB_OS_LIBS);
    return cmd_run(&cmd);
}

/* Test result codes for nob_run_test_argv. */
#define NOB_TEST_RESULT_PASS 0
#define NOB_TEST_RESULT_FAIL 1
#define NOB_TEST_RESULT_SKIP 2

static int nob_run_test_argv(const char *label, const char *const *argv,
                             size_t argc) {
    Nob_Test_Result result = {0};
    if (!nob_run_test_with_result(label, argv, argc, &result)) {
        return NOB_TEST_RESULT_FAIL;
    }
    if (result.skipped) {
        /* Extract suite name: basename without path and extension. */
        const char *suite_name = path_name(label);
        const char *dot = strrchr(suite_name, '.');
        if (dot) {
            char *name_only = nob_temp_strndup(suite_name, dot - suite_name);
            printf("SKIP %s: %s\n", name_only, result.skip_reason ? result.skip_reason : "no reason given");
        } else {
            printf("SKIP %s: %s\n", suite_name, result.skip_reason ? result.skip_reason : "no reason given");
        }
        printf("TESTS: 1 skipped\n");
        return NOB_TEST_RESULT_SKIP;  /* Skip is not a failure */
    }
    if (result.exit_code != 0) {
        nob_log(ERROR, "TEST failed: %s (exit %d)", label, result.exit_code);
        return NOB_TEST_RESULT_FAIL;
    }
    printf("TESTS: 1 passed\n");
    return NOB_TEST_RESULT_PASS;
}

static bool nob_run_test_exe(const char *exe) {
    int result = nob_run_test_argv(exe, &exe, 1);
    return result == NOB_TEST_RESULT_PASS || result == NOB_TEST_RESULT_SKIP;
}

/* Node.js suites (tests/*.js). node must be on PATH; dependencies are
 * installed once via npm when tests/node_modules is absent. */
static bool nob_have_node(void) {
    static const char *argv[] = {"node", "--version"};
    Cmd cmd = {0};
    Nob_Proc proc;
    int status;
    nob_cmd_append(&cmd, argv[0], argv[1]);
    proc = nob_cmd_start(&cmd);
    if (proc == NOB_INVALID_PROC) return false;
    do {
        status = nob_proc_poll(proc);
        if (status == 0) nob_sleep_ms(50);
    } while (status == 0);
    return status == 1;
}

static bool nob_ensure_node_deps(void) {
    if (file_exists("tests/node_modules/ws/package.json") > 0) return true;
    nob_log(INFO, "TEST: installing node dependencies (tests/node_modules missing)...");
    {
        /* npm ships as npm.cmd on Windows, which CreateProcess cannot run
         * directly -- go through the shell there, plain exec elsewhere. */
#ifdef _WIN32
        static const char *argv[] = {"cmd", "/c", "npm", "--prefix", "tests",
                                     "install", "--no-audit", "--no-fund"};
#else
        static const char *argv[] = {"npm", "--prefix", "tests",
                                     "install", "--no-audit", "--no-fund"};
#endif
        if (!nob_run_test_argv("npm install (tests/)", argv,
                               sizeof(argv) / sizeof(argv[0]))) {
            nob_log(ERROR, "TEST: npm install failed -- run `npm --prefix tests install` by hand");
            return false;
        }
    }
    return file_exists("tests/node_modules/ws/package.json") > 0;
}

/* JS suites are listed one repo-relative path per line in tests/suites.txt.
 * Both `nob -test` and `nob -test-only` read that registry so the two
 * commands cannot drift apart. */
#define NOB_SUITE_REGISTRY "tests/suites.txt"

static bool nob_read_suite_registry(Nob_String_Builder *registry) {
    if (!nob_read_entire_file(NOB_SUITE_REGISTRY, registry)) {
        nob_log(ERROR, "TEST: could not read suite registry %s", NOB_SUITE_REGISTRY);
        return false;
    }
    return true;
}

/* Return the next non-empty, non-comment line of the registry. */
static bool nob_next_suite_path(Nob_String_View *registry, Nob_String_View *path) {
    while (registry->count > 0) {
        Nob_String_View line = nob_sv_trim(nob_sv_chop_by_delim(registry, '\n'));
        if (line.count == 0 || line.data[0] == '#') continue;
        *path = line;
        return true;
    }
    return false;
}

/* A suite name is the registry file's basename without its `.js` suffix. */
static bool nob_suite_path_matches_name(Nob_String_View path, const char *suite) {
    const char *file_name = path_name(nob_temp_sv_to_cstr(path));
    size_t file_length = strlen(file_name);
    size_t suite_length = strlen(suite);
    return file_length == suite_length + 3 &&
           strncmp(file_name, suite, suite_length) == 0 &&
           strcmp(file_name + suite_length, ".js") == 0;
}

static bool nob_run_js_suite(const char *path) {
    const char *argv[] = {"node", path};
    int result = nob_run_test_argv(path, argv, 2);
    return result == NOB_TEST_RESULT_PASS || result == NOB_TEST_RESULT_SKIP;
}

/* Check if the host executable is older than any relay source file.
 * Returns true if the host needs to be rebuilt (stale or missing). */
static bool nob_host_is_stale(void) {
    struct stat host_stat;
    if (stat(NOB_OS_HOST_EXE, &host_stat) != 0) {
        return true; /* Host doesn't exist, needs to be built */
    }
    time_t host_mtime = host_stat.st_mtime;

    /* Check all host source files */
    const char *host_sources[] = { NOB_HOST_SOURCES };
    for (size_t i = 0; i < sizeof(host_sources) / sizeof(host_sources[0]); i++) {
        struct stat src_stat;
        if (stat(host_sources[i], &src_stat) == 0 && src_stat.st_mtime > host_mtime) {
            return true;
        }
    }

    /* Check NIP source files (registry + .c/.h files in src/nips/) */
    File_Paths nip_inputs = {0};
    if (nob_read_nip_build_inputs(&nip_inputs)) {
        for (size_t i = 0; i < nip_inputs.count; i++) {
            const char *name = path_name(nip_inputs.items[i]);
            char *full_path = nob_temp_sprintf("%s%s", SRC_FOLDER"nips/", name);
            struct stat src_stat;
            if (stat(full_path, &src_stat) == 0 && src_stat.st_mtime > host_mtime) {
                free(nip_inputs.items);
                return true;
            }
        }
        free(nip_inputs.items);
    }

    return false;
}

static bool nob_prepare_js_suites(void) {
    if (!nob_have_node()) {
        nob_log(ERROR, "TEST: `node` not found on PATH -- install Node 18+ to run the JS suites");
        return false;
    }
    if (!nob_ensure_node_deps()) return false;
    /* The JS suites spawn the relay themselves; make sure it exists and is up to date. */
    if (file_exists(NOB_OS_HOST_EXE) <= 0) {
        nob_log(INFO, "TEST: relay binary missing, building it first...");
        if (!nob_build_host(false)) {
            nob_log(ERROR, "TEST: relay build failed");
            return false;
        }
    } else if (nob_host_is_stale()) {
        nob_log(INFO, "Rebuilding stale host...");
        if (!nob_build_host(false)) {
            nob_log(ERROR, "TEST: relay rebuild failed");
            return false;
        }
    }
    return true;
}

static bool nob_run_node_tests(void) {
    Nob_String_Builder registry = {0};
    Nob_String_View registry_view;
    Nob_String_View path;
    size_t ran = 0;
    size_t failed = 0;
    size_t skipped = 0;
    if (!nob_prepare_js_suites()) return false;
    if (!nob_read_suite_registry(&registry)) {
        free(registry.items);
        return false;
    }
    registry_view = nob_sv_from_parts(registry.items, registry.count);
    while (nob_next_suite_path(&registry_view, &path)) {
        const char *suite_path = nob_temp_sv_to_cstr(path);
        ran++;
        Nob_Test_Result result = {0};
        if (!nob_run_test_with_result(suite_path, (const char *[]){"node", suite_path}, 2, &result)) {
            failed++;
            continue;
        }
        if (result.skipped) {
            skipped++;
            const char *path_cstr = nob_temp_sv_to_cstr(path);
            const char *suite_name = path_name(path_cstr);
            const char *dot = strrchr(suite_name, '.');
            if (dot) {
                char *name_only = nob_temp_strndup(suite_name, dot - suite_name);
                printf("SKIP %s: %s\n", name_only, result.skip_reason ? result.skip_reason : "no reason given");
            } else {
                printf("SKIP %s: %s\n", suite_name, result.skip_reason ? result.skip_reason : "no reason given");
            }
        } else if (result.exit_code != 0) {
            failed++;
            nob_log(ERROR, "TEST failed: %s (exit %d)", suite_path, result.exit_code);
        }
    }
    free(registry.items);
    if (ran == 0) {
        nob_log(ERROR, "TEST: suite registry %s is empty", NOB_SUITE_REGISTRY);
        return false;
    }
    if (skipped) {
        nob_log(INFO, "TESTS: %lu JS suite(s) skipped", (unsigned long)skipped);
    }
    if (failed) {
        nob_log(ERROR, "TESTS: %lu JS suite(s) failed", (unsigned long)failed);
        return false;
    }
    return true;
}

typedef struct {
    const char *src;
    const char *exe;
    const char *const *deps;
    size_t ndeps;
    bool need_secp;
} Nob_Test_Case;

static const char *const nob_crypto_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"crypto.c",
    SRC_FOLDER"nips/nip26.c",
    SRC_FOLDER"nips/nip_capability.c",
    SRC_FOLDER"nostrogotho.c",
    SRC_FOLDER"protocol/tag_iter.c",
    SRC_FOLDER"protocol/event_tags.c",
    SRC_FOLDER"json_util.c",
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
};
static const char *const nob_fuzz_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"json_util.c",
    SRC_FOLDER"nostrogotho.c",
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
};
static const char *const nob_composition_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"nips/nip_capability.c",
};
/* test_nip28.c: NIP-28 public-chat kind claims (40-44) composed through
 * a provider-filled registry. Links the nip28 module with the registry,
 * plus the tag/json helpers its validation slices use
 * (event_tags -> tag_iter -> json_util -> mongoose for mg_json_*). */
static const char *const nob_nip28_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"nips/nip28.c",
    SRC_FOLDER"nips/nip_capability.c",
    SRC_FOLDER"protocol/event_tags.c",
    SRC_FOLDER"protocol/tag_iter.c",
    SRC_FOLDER"json_util.c",
    SRC_FOLDER"nostrogotho.c", /* tag_alloc/tag_free/event_release (json_util.c) */
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
};
static const char *const nob_hotreload_test_srcs[] = {
    "tests/test_seams.c",
    NOB_TEST_NHR_PLATFORM,
    SRC_FOLDER"nips/nip_capability.c",
};
static const char *const nob_crash_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"runtime/crash.c",
};
static const char *const nob_sha256_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"nips/nip26.c",
    SRC_FOLDER"nips/nip_capability.c",
    SRC_FOLDER"nostrogotho.c",
    SRC_FOLDER"protocol/tag_iter.c",
    SRC_FOLDER"protocol/event_tags.c",
    SRC_FOLDER"json_util.c",
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
};
static const char *const nob_storage_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"storage.c",
    SRC_FOLDER"nostrogotho.c",
    SRC_FOLDER"log.c",
    THIRD_PARTY_FOLDER"sqlite3.c",
};
/* test_json_util.c needs the same objects as the fuzzer. */
static const char *const nob_runtime_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"runtime/validation_pool.c",
    SRC_FOLDER"runtime/fanout_worker.c",
    SRC_FOLDER"runtime/writer.c",
    SRC_FOLDER"subscriptions/subscription_manager.c",
    SRC_FOLDER"relay/connection_session.c",
    SRC_FOLDER"event_cache.c",
    SRC_FOLDER"storage.c",
    SRC_FOLDER"nostrogotho.c",
    SRC_FOLDER"json_util.c",
    SRC_FOLDER"log.c",
    SRC_FOLDER"crypto.c",
    SRC_FOLDER"protocol/protocol.c",
    SRC_FOLDER"protocol/parser.c",
    SRC_FOLDER"protocol/tag_iter.c",
    SRC_FOLDER"protocol/event_tags.c",
    SRC_FOLDER"nips/nip26.c",
    SRC_FOLDER"nips/nip_capability.c",
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
    THIRD_PARTY_FOLDER"sqlite3.c",
};

/* test_nip09.c: the NIP-09 kind-5 deletion handler (src/nips/nip09.c) driven
 * against a fake storage context the test supplies, so no database file is
 * opened. Links the nip09 module with the registry, plus the tag/json link
 * deps its deletion path uses (event_tags -> tag_iter -> json_util ->
 * mongoose for mg_json_*). */
static const char *const nob_nip09_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"nips/nip09.c",
    SRC_FOLDER"nips/nip_capability.c",
    SRC_FOLDER"protocol/event_tags.c",
    SRC_FOLDER"protocol/tag_iter.c",
    SRC_FOLDER"json_util.c",
    SRC_FOLDER"nostrogotho.c", /* event_dup/event_free/event_release (nostrogotho.c) */
    THIRD_PARTY_FOLDER"mongoose/mongoose.c",
};
/* test_config.c: the config document loader (src/relay/config_file.c) plus
 * the defaults it writes (src/relay/config.c) and the logger it warns
 * through (src/log.c). No storage or network code is involved. */
static const char *const nob_config_test_srcs[] = {
    "tests/test_seams.c",
    SRC_FOLDER"relay/config_file.c",
    SRC_FOLDER"relay/config.c",
    SRC_FOLDER"log.c",
};

/* Every C test the -test target builds and runs. A suite name is the test
 * source's basename without its .c suffix, e.g. tests/test_storage.c is
 * suite "test_storage". */
static const Nob_Test_Case nob_c_tests[] = {
    { "tests/test_crypto.c", NOB_TEST_EXE("test_crypto"),
      nob_crypto_test_srcs, sizeof(nob_crypto_test_srcs) / sizeof(nob_crypto_test_srcs[0]), true },
    { "tests/test_json_fuzz.c", NOB_TEST_EXE("test_json_fuzz"),
      nob_fuzz_test_srcs, sizeof(nob_fuzz_test_srcs) / sizeof(nob_fuzz_test_srcs[0]), false },
    { "tests/test_nip_composition.c", NOB_TEST_EXE("test_nip_composition"),
      nob_composition_test_srcs, sizeof(nob_composition_test_srcs) / sizeof(nob_composition_test_srcs[0]), false },
    /* test_nip28.c: NIP-28 kind-claim composition (kinds 40-44); the
     * test fills event_t fields directly, so no signing -> no secp. */
    { "tests/test_nip28.c", NOB_TEST_EXE("test_nip28"),
      nob_nip28_test_srcs, sizeof(nob_nip28_test_srcs) / sizeof(nob_nip28_test_srcs[0]), false },
    { "tests/test_hotreload.c", NOB_TEST_EXE("test_hotreload"),
      nob_hotreload_test_srcs, sizeof(nob_hotreload_test_srcs) / sizeof(nob_hotreload_test_srcs[0]), false },
    /* test_sha256.c #includes src/crypto.c directly, so crypto.c itself
     * must NOT be linked (but its dependencies must). */
    { "tests/test_sha256.c", NOB_TEST_EXE("test_sha256"),
      nob_sha256_test_srcs, sizeof(nob_sha256_test_srcs) / sizeof(nob_sha256_test_srcs[0]), true },
    { "tests/test_storage.c", NOB_TEST_EXE("test_storage"),
      nob_storage_test_srcs, sizeof(nob_storage_test_srcs) / sizeof(nob_storage_test_srcs[0]), false },
    { "tests/test_json_util.c", NOB_TEST_EXE("test_json_util"),
      nob_fuzz_test_srcs, sizeof(nob_fuzz_test_srcs) / sizeof(nob_fuzz_test_srcs[0]), false },
    /* test_runtime.c covers the worker pools (validation crypto core,
     * inbox ordering, pool roundtrip, fanout collect + concurrency). */
    { "tests/test_runtime.c", NOB_TEST_EXE("test_runtime"),
      nob_runtime_test_srcs, sizeof(nob_runtime_test_srcs) / sizeof(nob_runtime_test_srcs[0]), true },
    /* test_crash.c prints a stack trace without dying; verifies the
     * crash handler installs and backtrace/CaptureStackBackTrace path
     * runs in this toolchain. */
    { "tests/test_crash.c", NOB_TEST_EXE("test_crash"),
      nob_crash_test_srcs, sizeof(nob_crash_test_srcs) / sizeof(nob_crash_test_srcs[0]), false },
    /* test_config.c: the config document loader must reject trailing
     * garbage after a scalar value. */
    { "tests/test_config.c", NOB_TEST_EXE("test_config"),
      nob_config_test_srcs, sizeof(nob_config_test_srcs) / sizeof(nob_config_test_srcs[0]), false },
    /* test_nip09.c: NIP-09 kind-5 `a`-tag deletion against a fake storage
     * context; the test fills event_t fields directly, so no signing ->
     * no secp. */
    { "tests/test_nip09.c", NOB_TEST_EXE("test_nip09"),
      nob_nip09_test_srcs, sizeof(nob_nip09_test_srcs) / sizeof(nob_nip09_test_srcs[0]), false },
};

static int nob_build_and_run_tests(void) {
    size_t i;
    size_t failed = 0;
    size_t skipped = 0;
    /* test_crash.c popen()s build/test_crash_fixtures(.exe), so build the
     * fixture binary first with the same compiler flags and dependency set
     * as test_crash (it is a fixture, not a test: the table only builds and
     * runs it under test_crash's own subprocess check). */
    nob_log(INFO, "TEST build: tests/crash_fixtures.c");
    if (!nob_build_one_test("tests/crash_fixtures.c",
                            NOB_TEST_EXE("test_crash_fixtures"),
                            nob_crash_test_srcs,
                            sizeof(nob_crash_test_srcs) / sizeof(nob_crash_test_srcs[0]),
                            false)) {
        nob_log(ERROR, "TEST build failed: tests/crash_fixtures.c");
        failed++;
    }
    for (i = 0; i < sizeof(nob_c_tests) / sizeof(nob_c_tests[0]); i++) {
        nob_log(INFO, "TEST build: %s", nob_c_tests[i].src);
        if (!nob_build_one_test(nob_c_tests[i].src, nob_c_tests[i].exe, nob_c_tests[i].deps,
                                nob_c_tests[i].ndeps, nob_c_tests[i].need_secp)) {
            nob_log(ERROR, "TEST build failed: %s", nob_c_tests[i].src);
            failed++;
            continue;
        }
        Nob_Test_Result result = {0};
        if (!nob_run_test_with_result(nob_c_tests[i].exe, &nob_c_tests[i].exe, 1, &result)) {
            failed++;
            continue;
        }
        if (result.skipped) {
            skipped++;
            const char *suite_name = path_name(nob_c_tests[i].exe);
            const char *dot = strrchr(suite_name, '.');
            if (dot) {
                char *name_only = nob_temp_strndup(suite_name, dot - suite_name);
                printf("SKIP %s: %s\n", name_only, result.skip_reason ? result.skip_reason : "no reason given");
            } else {
                printf("SKIP %s: %s\n", suite_name, result.skip_reason ? result.skip_reason : "no reason given");
            }
        } else if (result.exit_code != 0) {
            failed++;
            nob_log(ERROR, "TEST failed: %s (exit %d)", nob_c_tests[i].exe, result.exit_code);
        }
    }
    /* Node.js suites (exit codes verified the same way). */
    /* Note: nob_run_node_tests now tracks its own skips and logs them. */
    if (!nob_run_node_tests()) failed++;
    if (skipped) {
        nob_log(INFO, "TESTS: %lu C suite(s) skipped", (unsigned long)skipped);
    }
    if (failed) {
        nob_log(ERROR, "TESTS: %lu suite(s) failed", (unsigned long)failed);
        return 1;
    }
    if (skipped) {
        nob_log(INFO, "TESTS: all suites passed (%lu skipped)", (unsigned long)skipped);
    } else {
        nob_log(INFO, "TESTS: all suites passed");
    }
    nob_log(INFO, "NOTE: tests/hotreload_live_smoke.js is interactive (it waits "
                  "20s for a manual module rebuild) and is intentionally not "
                  "part of -test; automated live-reload is covered by "
                  "tests/test_hotreload_ws.js");
    return 0;
}

/* A C suite name is a test source's basename without its `.c` suffix:
 * tests/test_storage.c answers to "test_storage". */
static bool nob_c_suite_matches_source(const char *test_src, const char *suite) {
    const char *file_name = path_name(test_src);
    size_t file_length = strlen(file_name);
    size_t suite_length = strlen(suite);
    return file_length == suite_length + 2 &&
           strncmp(file_name, suite, suite_length) == 0 &&
           strcmp(file_name + suite_length, ".c") == 0;
}

static const Nob_Test_Case *nob_find_c_test_case(const char *suite) {
    size_t i;
    for (i = 0; i < sizeof(nob_c_tests) / sizeof(nob_c_tests[0]); i++) {
        if (nob_c_suite_matches_source(nob_c_tests[i].src, suite)) {
            return &nob_c_tests[i];
        }
    }
    return NULL;
}

static bool nob_run_c_test_only(const Nob_Test_Case *test) {
    nob_log(INFO, "TEST build: %s", test->src);
    if (!nob_build_one_test(test->src, test->exe, test->deps,
                            test->ndeps, test->need_secp)) {
        nob_log(ERROR, "TEST build failed: %s", test->src);
        return false;
    }
    return nob_run_test_exe(test->exe);
}

/* Return the suite's registry path, or NULL when the name is not listed.
 * The path lives in the temporary allocation arena, so it stays valid
 * after the registry buffer is freed. */
static const char *nob_find_js_suite_path(const char *suite) {
    Nob_String_Builder registry = {0};
    Nob_String_View registry_view;
    Nob_String_View path;
    const char *found = NULL;
    if (!nob_read_suite_registry(&registry)) {
        free(registry.items);
        return NULL;
    }
    registry_view = nob_sv_from_parts(registry.items, registry.count);
    while (nob_next_suite_path(&registry_view, &path)) {
        if (!nob_suite_path_matches_name(path, suite)) continue;
        found = nob_temp_sv_to_cstr(path);
        break;
    }
    free(registry.items);
    return found;
}

/* Resolve a suite name to either a C test binary or a `.js` file in the
 * shared registry, then build/run just that suite. A name that matches both
 * runs the C test. An unknown name is rejected before any relay or
 * dependency build starts. */
static bool nob_run_test_only(const char *suite) {
    const Nob_Test_Case *c_test = nob_find_c_test_case(suite);
    const char *js_suite_path;

    if (c_test != NULL) {
        bool result = nob_run_c_test_only(c_test);
        /* Print summary for single C test run. */
        return result;
    }

    js_suite_path = nob_find_js_suite_path(suite);
    if (js_suite_path == NULL) {
        nob_log(ERROR, "TEST: unknown suite '%s'", suite);
        nob_log(ERROR, "Usage: nob -test-only <suite>  (a C test name or a JS suite in %s)",
                NOB_SUITE_REGISTRY);
        return false;
    }
    if (!nob_prepare_js_suites()) return false;
    return nob_run_js_suite(js_suite_path);
}

/* ============================================================================
 * Benchmark (tests/test_bench.js).
 *
 * Isolated from -test: builds the relay if missing, ensures node deps,
 * then runs ONLY the bench suite. Extra args after -bench are forwarded
 * to the bench script (e.g. `nob -bench --quick`,
 * `nob -bench -- --events 5000`). Perf numbers are report-only; any
 * functional failure (rejected OK, missing EOSE, timeout) exits nonzero.
 * ============================================================================ */

static int nob_run_bench(int argc, char **argv) {
    size_t i;
    if (!nob_have_node()) {
        nob_log(ERROR, "BENCH: `node` not found on PATH -- install Node 18+");
        return 1;
    }
    if (!nob_ensure_node_deps()) return 1;
    if (file_exists(NOB_OS_HOST_EXE) <= 0) {
        nob_log(INFO, "BENCH: relay binary missing, building it first...");
        if (!nob_build_host(false)) {
            nob_log(ERROR, "BENCH: relay build failed");
            return 1;
        }
    }
    {
        Cmd cmd = {0};
        int dashdash;
        /* Bench scripts (all fixed-ported into their own ranges, see each
         * file's header): generic workloads 7480-7482, NIP-02 follow-list
         * ladder 7485. Unknown args are ignored by each parser, so the
         * same forwarding works for both suites. */
        static const char *bench_scripts[] = {
            "tests/test_bench.js",
            "tests/test_bench_followlist.js",
        };
        for (size_t s = 0; s < sizeof(bench_scripts) / sizeof(bench_scripts[0]); s++) {
            nob_cmd_append(&cmd, "node", bench_scripts[s]);
            /* Forward everything after -bench, skipping a bare `--`. */
            dashdash = 0;
            for (i = 2; i < (size_t)argc; i++) {
                if (!dashdash && strcmp(argv[i], "--") == 0) {
                    dashdash = 1;
                    continue;
                }
                nob_cmd_append(&cmd, argv[i]);
            }
            if (!cmd_run(&cmd)) {
                nob_log(ERROR, "BENCH: %s failed", bench_scripts[s]);
                return 1;
            }
        }
    }
    nob_log(INFO, "BENCH: done (see build/bench_results.json, build/bench_followlist_results.json)");
    return 0;
}

#endif /* NOB_COMMON_H_ */
