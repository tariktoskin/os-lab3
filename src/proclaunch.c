#include "proclaunch.h"

#ifdef _WIN32
/* ===================== WINDOWS ===================== */
#include <windows.h>
#include <stdlib.h>
#include <string.h>

/* Считает, сколько символов займёт аргумент в кавычках, и (если out != NULL) пишет его. */
static size_t quote_arg(const char *arg, char *out)
{
    size_t n = 0;
    size_t bs = 0;                      /* сколько обратных слешей подряд */
    const char *p;

    if (out) out[n] = '"';
    n++;
    for (p = arg; *p; p++) {
        if (*p == '\\') {
            bs++;
            if (out) out[n] = '\\';
            n++;
        } else if (*p == '"') {
            /* слеши перед кавычкой удваиваем, потом \" */
            size_t i;
            for (i = 0; i < bs; i++) { if (out) out[n] = '\\'; n++; }
            bs = 0;
            if (out) out[n] = '\\';
            n++;
            if (out) out[n] = '"';
            n++;
        } else {
            bs = 0;
            if (out) out[n] = *p;
            n++;
        }
    }
    /* слеши перед закрывающей кавычкой тоже удваиваем */
    {
        size_t i;
        for (i = 0; i < bs; i++) { if (out) out[n] = '\\'; n++; }
    }
    if (out) out[n] = '"';
    n++;
    return n;
}

static char *build_cmdline(const char *const argv[])
{
    size_t total = 1;                   /* под '\0' */
    size_t pos = 0;
    int i;
    char *cmd;

    for (i = 0; argv[i]; i++)
        total += quote_arg(argv[i], NULL) + 1;   /* + пробел */

    cmd = (char *)malloc(total);
    if (!cmd) return NULL;

    for (i = 0; argv[i]; i++) {
        if (i > 0) cmd[pos++] = ' ';
        pos += quote_arg(argv[i], cmd + pos);
    }
    cmd[pos] = '\0';
    return cmd;
}

int pl_start(const char *const argv[], pl_process *proc)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char *cmd;
    BOOL ok;

    if (!argv || !argv[0] || !proc) return -1;
    cmd = build_cmdline(argv);
    if (!cmd) return -1;

    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    ZeroMemory(&pi, sizeof pi);

    ok = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(cmd);
    if (!ok) return -1;

    CloseHandle(pi.hThread);
    proc->handle = (intptr_t)pi.hProcess;
    proc->pid = (long)pi.dwProcessId;
    return 0;
}

int pl_wait(pl_process *proc, int *exit_code)
{
    HANDLE h;
    DWORD code;

    if (!proc || !proc->handle) return -1;
    h = (HANDLE)proc->handle;
    if (WaitForSingleObject(h, INFINITE) != WAIT_OBJECT_0) return -1;
    if (!GetExitCodeProcess(h, &code)) return -1;
    CloseHandle(h);
    proc->handle = 0;
    if (exit_code) *exit_code = (int)code;
    return 0;
}

int pl_poll(pl_process *proc, int *exit_code)
{
    HANDLE h;
    DWORD r, code;

    if (!proc || !proc->handle) return -1;
    h = (HANDLE)proc->handle;
    r = WaitForSingleObject(h, 0);
    if (r == WAIT_TIMEOUT) return 0;
    if (r != WAIT_OBJECT_0) return -1;
    if (!GetExitCodeProcess(h, &code)) return -1;
    CloseHandle(h);
    proc->handle = 0;
    if (exit_code) *exit_code = (int)code;
    return 1;
}

#else
/* ===================== POSIX ===================== */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int pl_start(const char *const argv[], pl_process *proc)
{
    int fd[2];
    pid_t pid;
    int child_errno = 0;
    ssize_t n;

    if (!argv || !argv[0] || !proc) return -1;
    if (pipe(fd) != 0) return -1;
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);   /* при успешном exec труба закроется сама */

    pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return -1;
    }
    if (pid == 0) {                       /* ребёнок */
        close(fd[0]);
        execvp(argv[0], (char *const *)argv);
        child_errno = errno;              /* сюда попадаем, только если exec не удался */
        (void)!write(fd[1], &child_errno, sizeof child_errno);
        _exit(127);
    }

    /* родитель */
    close(fd[1]);
    do {
        n = read(fd[0], &child_errno, sizeof child_errno);
    } while (n < 0 && errno == EINTR);
    close(fd[0]);

    if (n > 0) {                          /* ребёнок успел сообщить об ошибке exec */
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}  /* убираем зомби */
        return -1;
    }
    proc->pid = (long)pid;
    proc->handle = 0;
    return 0;
}

static int decode(int status)
{
    if (WIFEXITED(status))   return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

int pl_wait(pl_process *proc, int *exit_code)
{
    int status;
    pid_t r;

    if (!proc || proc->pid <= 0) return -1;
    do {
        r = waitpid((pid_t)proc->pid, &status, 0);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    proc->pid = 0;
    if (exit_code) *exit_code = decode(status);
    return 0;
}

int pl_poll(pl_process *proc, int *exit_code)
{
    int status;
    pid_t r;

    if (!proc || proc->pid <= 0) return -1;
    do {
        r = waitpid((pid_t)proc->pid, &status, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    if (r == 0) return 0;                 /* ещё работает */
    proc->pid = 0;
    if (exit_code) *exit_code = decode(status);
    return 1;
}
#endif

