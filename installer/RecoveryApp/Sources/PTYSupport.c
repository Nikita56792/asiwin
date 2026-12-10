/*
 * PTYSupport.c - Async-signal-safe POSIX PTY process launcher for AsiWin Recovery.
 * SPDX-License-Identifier: MIT
 */

#include "PTYSupport.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

AsiWinPTYProcess asiwin_pty_spawn(const char *path, char *const argv[]) {
    AsiWinPTYProcess result = { -1, -1, 0 };
    if (path == NULL || argv == NULL) {
        result.err_no = EINVAL;
        return result;
    }

    struct winsize ws;
    ws.ws_row = 32;
    ws.ws_col = 120;
    ws.ws_xpixel = 0;
    ws.ws_ypixel = 0;

    int master_fd = -1;
    int slave_fd = -1;
    if (openpty(&master_fd, &slave_fd, NULL, NULL, &ws) < 0) {
        result.err_no = errno;
        return result;
    }

    /*
     * Ensure ECHO starts enabled and ECHONL disabled so password readers
     * (getpass/readpassphrase) produce an observable ECHO -> !ECHO transition
     * once their TCSAFLUSH completes.
     */
    struct termios term;
    if (tcgetattr(slave_fd, &term) == 0) {
        term.c_lflag |= (tcflag_t)ECHO;
        term.c_lflag &= ~(tcflag_t)ECHONL;
        (void)tcsetattr(slave_fd, TCSANOW, &term);
    }

    (void)fcntl(master_fd, F_SETFD, FD_CLOEXEC);
    (void)fcntl(slave_fd, F_SETFD, FD_CLOEXEC);

    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 4096) {
        max_fd = 1024;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int saved = errno;
        close(master_fd);
        close(slave_fd);
        result.err_no = saved;
        return result;
    }

    if (pid == 0) {
        /* Child process: ONLY async-signal-safe POSIX syscalls before execv(). */
        close(master_fd);
        (void)setsid();
        (void)ioctl(slave_fd, TIOCSCTTY, 0);

        if (dup2(slave_fd, STDIN_FILENO) < 0 ||
            dup2(slave_fd, STDOUT_FILENO) < 0 ||
            dup2(slave_fd, STDERR_FILENO) < 0) {
            _exit(126);
        }

        if (slave_fd > STDERR_FILENO) {
            close(slave_fd);
        }

        for (int fd = 3; fd < (int)max_fd; fd++) {
            close(fd);
        }

        /* Reset signal dispositions inherited from AppKit parent. */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGHUP, SIG_DFL);

        execv(path, argv);
        _exit(127);
    }

    /* Parent process */
    close(slave_fd);

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    }

    result.pid = pid;
    result.master_fd = master_fd;
    result.err_no = 0;
    return result;
}

int asiwin_pty_waitpid(pid_t pid, int nonblocking, int *exit_code_out, int *signal_out) {
    int status = 0;
    int options = nonblocking ? WNOHANG : 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, options);
    } while (w < 0 && errno == EINTR);

    if (w == 0) {
        return 0;
    }
    if (w < 0) {
        return -1;
    }

    if (WIFEXITED(status)) {
        if (exit_code_out != NULL) {
            *exit_code_out = WEXITSTATUS(status);
        }
        if (signal_out != NULL) {
            *signal_out = 0;
        }
    } else if (WIFSIGNALED(status)) {
        if (exit_code_out != NULL) {
            *exit_code_out = 128 + WTERMSIG(status);
        }
        if (signal_out != NULL) {
            *signal_out = WTERMSIG(status);
        }
    } else {
        if (exit_code_out != NULL) {
            *exit_code_out = 1;
        }
        if (signal_out != NULL) {
            *signal_out = 0;
        }
    }

    return 1;
}
