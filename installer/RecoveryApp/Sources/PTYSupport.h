/*
 * PTYSupport.h - Async-signal-safe POSIX PTY process launcher for AsiWin Recovery.
 * SPDX-License-Identifier: MIT
 */

#ifndef ASIWIN_PTY_SUPPORT_H
#define ASIWIN_PTY_SUPPORT_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    pid_t pid;
    int master_fd;
    int err_no;
} AsiWinPTYProcess;

/*
 * Spawn `path` with `argv` attached to a new controlling pseudo-terminal (/dev/tty).
 * Uses only async-signal-safe POSIX calls between fork() and execv().
 * On success, returns pid > 0, master_fd >= 0 (configured O_NONBLOCK + FD_CLOEXEC), err_no == 0.
 */
AsiWinPTYProcess asiwin_pty_spawn(const char *path, char *const argv[]);

/*
 * Non-blocking or blocking waitpid wrapper that decodes WIFEXITED / WIFSIGNALED.
 * Returns:
 *   1 if child exited/terminated (sets *exit_code_out and *signal_out),
 *   0 if WNOHANG and child is still running,
 *  -1 on error (sets errno).
 */
int asiwin_pty_waitpid(pid_t pid, int nonblocking, int *exit_code_out, int *signal_out);

#ifdef __cplusplus
}
#endif

#endif /* ASIWIN_PTY_SUPPORT_H */
