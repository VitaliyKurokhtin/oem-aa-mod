// SPDX-License-Identifier: AGPL-3.0-or-later
//
// ap_spawn.h — start a shell script fully detached from the calling process.
//
// Used by libpatch-aap_service to start the wireless AA AP script on the
// built-in radio without an sm.conf service. The child gets its own session,
// default signal dispositions and an empty signal mask (SIG_IGN and blocked
// signals would otherwise survive execve: with SIGCHLD ignored, aaw_listend's
// waitpid would fail with ECHILD), stdin from /dev/null, stdout/stderr to
// `log_path`, no inherited descriptors above 2 and a fixed, clean environment
// (no LD_PRELOAD, so nothing it starts loads the shim). The double fork means the caller never has a zombie and never
// waits for the script. Only async-signal-safe calls run between fork and
// exec, so it is safe in a multithreaded process.
//
// Header-only, like common/config.h, so test/ap_spawn_test.cpp can exercise
// the same code on the build host.

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ap_spawn {

// Returns the pid of the intermediate child (already reaped), or -1 when
// nothing was started (empty/unreadable script or fork failure). `shell` is
// the interpreter; only the self-test passes another one, to see the signal
// state right after execve (a shell would reset part of it on start-up).
inline pid_t start_detached(const char *script, const char *log_path,
                            const char *shell = "/bin/sh")
{
    if (!script || !script[0] || access(script, R_OK) != 0) return -1;
    static char *const envp[] = {
        const_cast<char *>("PATH=/usr/sbin:/usr/bin:/sbin:/bin"),
        const_cast<char *>("HOME=/"),
        nullptr
    };
    char *const argv[] = { const_cast<char *>("sh"), const_cast<char *>(script), nullptr };
    // Descriptor limit, read before fork: getrlimit is not on the
    // async-signal-safe list. Capped so a huge limit cannot stall the child.
    int max_fd = 1024;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        max_fd = rl.rlim_cur > 65536 ? 65536 : static_cast<int>(rl.rlim_cur);
    const pid_t first = fork();
    if (first < 0) return -1;
    if (first == 0) {
        setsid();
        const pid_t second = fork();
        if (second == 0) {
            // Default handling for every signal and nothing blocked, whatever
            // aap_service had (sigaction fails harmlessly for KILL/STOP).
            struct sigaction dfl = {};
            dfl.sa_handler = SIG_DFL;
            for (int sig = 1; sig < NSIG; ++sig) sigaction(sig, &dfl, nullptr);
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, nullptr);
            const int nul = open("/dev/null", O_RDONLY);
            const int out = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (nul >= 0) dup2(nul, 0);
            if (out >= 0) { dup2(out, 1); dup2(out, 2); }
            for (int fd = 3; fd < max_fd; ++fd) close(fd);
            execve(shell, argv, envp);
            _exit(127);
        }
        _exit(second < 0 ? 1 : 0);
    }
    int status = 0;
    while (waitpid(first, &status, 0) < 0) {
        // EINTR: retry; anything else: give up waiting, the child exits anyway.
        if (errno != EINTR) break;
    }
    return first;
}

} // namespace ap_spawn
