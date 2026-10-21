#ifndef CRASH_H_
#define CRASH_H_

/* Minimal crash handler: readable stacktrace on stderr, no files.
 *
 * On crash the handler prints function + file:line for each frame
 * (via batched addr2line) so you can find what led to the error.
 * Nothing is written to disk; no crashes/ folder, no records.
 *
 * Requires dev flags: -g -Og -fno-omit-frame-pointer -rdynamic
 * (Linux) / -g -Og -fno-omit-frame-pointer (MinGW) + -DCRASH_DEBUG.
 * Without CRASH_DEBUG everything compiles to nothing.
 */

void crash_install_handlers(void);

/* Print current stack to stderr (for smoke tests, never fatal). */
void crash_print_stacktrace(void);

#endif /* CRASH_H_ */
