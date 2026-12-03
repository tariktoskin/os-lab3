#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

#include "platform.h"
#include "proclaunch.h"
#include "shared.h"

static const char *LOG_NAME = "lab3.log";
static const char *SHARED_NAME = "lab3";

static FILE *g_log = nullptr;
static std::atomic<bool> g_stop{false};

static pl_process g_child[2];
static int g_running[2] = {0, 0};

/* Пишет строку в лог. Вызывать ТОЛЬКО под замком shared_lock(). */
static void log_line(const char *fmt, ...)
{
    char t[64];
    format_time(t, sizeof t);
    fprintf(g_log, "%s [pid %ld] ", t, my_pid());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

/* ---------------- копии ---------------- */

static int run_copy(int which)
{
    g_log = fopen(LOG_NAME, "a");
    if (!g_log) return 1;
    if (!shared_open(SHARED_NAME)) { fclose(g_log); return 1; }

    if (which == 1) {
        shared_lock();
        log_line("start (copy 1)");
        shared_data()->counter += 10;
        log_line("exit (copy 1)");
        shared_unlock();
    } else {
        shared_lock();
        log_line("start (copy 2)");
        shared_data()->counter *= 2;
        shared_unlock();
        sleep_ms(2000);                       /* замок НЕ держим */
        shared_lock();
        shared_data()->counter /= 2;
        log_line("exit (copy 2)");
        shared_unlock();
    }
    shared_close();
    fclose(g_log);
    return 0;
}

static void start_copies(const std::string &self)
{
    for (int i = 0; i < 2; i++) {
        if (g_running[i]) {                   /* прошлая копия ещё жива */
            shared_lock();
            log_line("copy %d (pid %ld) is still running, not started", i + 1, g_child[i].pid);
            shared_unlock();
            continue;
        }
        const char *args[] = { self.c_str(), i == 0 ? "--copy1" : "--copy2", NULL };
        g_running[i] = (pl_start(args, &g_child[i]) == 0);
        if (!g_running[i]) {
            shared_lock();
            log_line("failed to start copy %d", i + 1);
            shared_unlock();
        }
    }
}

/* ---------------- таймер ---------------- */

static void timer_thread(std::string self)
{
    int64_t now = mono_ms();
    int64_t next_tick = now + 300;
    int64_t next_log = now + 1000;
    int64_t next_copy = now + 3000;

    while (!g_stop) {
        int64_t left = next_tick - mono_ms();
        if (left > 0) { sleep_ms((int)(left > 100 ? 100 : left)); continue; }
        next_tick += 300;                     /* от расписания, а не от «сейчас» */

        /* забираем завершившиеся копии, чтобы не было зомби */
        for (int i = 0; i < 2; i++) {
            if (g_running[i]) {
                int code;
                if (pl_poll(&g_child[i], &code) != 0) g_running[i] = 0;
            }
        }

        /* счётчик + выборы ведущего */
        shared_lock();
        SharedData *d = shared_data();
        d->counter += 1;
        now = mono_ms();
        if (d->leader_pid == my_pid()) {
            d->leader_beat = now;
        } else if (d->leader_pid == 0 || now - d->leader_beat > 1000) {
            d->leader_pid = my_pid();
            d->leader_beat = now;
            log_line("became the leader");
        }
        bool leader = (d->leader_pid == my_pid());
        shared_unlock();

        if (now >= next_log) {
            next_log += 1000;
            if (leader) {
                shared_lock();
                log_line("counter = %lld", (long long)shared_data()->counter);
                shared_unlock();
            }
        }
        if (now >= next_copy) {
            next_copy += 3000;
            if (leader) start_copies(self);
        }
    }
}

/* ---------------- Ctrl+C ---------------- */

#ifdef _WIN32
static std::atomic<bool> g_cleanup_done{false};

static BOOL WINAPI on_ctrl(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_stop = true;
        CloseHandle(GetStdHandle(STD_INPUT_HANDLE));     /* fgets вернёт NULL */
        for (int i = 0; i < 50 && !g_cleanup_done; i++) Sleep(100);
        return TRUE;
    }
    return FALSE;
}
#else
static void on_sigint(int) { g_stop = true; }
#endif

/* ---------------- main ---------------- */

int main(int argc, char *argv[])
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif

    if (argc >= 2 && strcmp(argv[1], "--copy1") == 0) return run_copy(1);
    if (argc >= 2 && strcmp(argv[1], "--copy2") == 0) return run_copy(2);

    g_log = fopen(LOG_NAME, "a");
    if (!g_log) { fprintf(stderr, "cannot open %s\n", LOG_NAME); return 1; }
    if (!shared_open(SHARED_NAME)) { fprintf(stderr, "shared memory error\n"); return 1; }

    shared_lock();
    log_line("started");
    shared_unlock();

    std::string self = self_path();

#ifdef _WIN32
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    std::thread timer(timer_thread, self);
#else
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_BLOCK, &set, &old);          /* поток таймера SIGINT не получит */
    std::thread timer(timer_thread, self);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;                       /* sa_flags = 0: fgets прервётся */
    sigaction(SIGINT, &sa, NULL);
#endif

    printf("Введите число - новое значение счётчика, q - выход.\n");
    char line[256];
    while (!g_stop && fgets(line, sizeof line, stdin)) {
        if (line[0] == 'q') break;
        char *end = nullptr;
        long long v = strtoll(line, &end, 10);
        if (end == line) continue;                   /* не число - игнорируем */
        shared_lock();
        shared_data()->counter = v;
        log_line("counter set to %lld by user", v);
        shared_unlock();
    }

    /* ---- выход ---- */
    g_stop = true;
    timer.join();

    shared_lock();
    if (shared_data()->leader_pid == my_pid()) shared_data()->leader_pid = 0;
    shared_unlock();

    for (int i = 0; i < 2; i++) {
        if (g_running[i]) {
            int code;
            pl_wait(&g_child[i], &code);
            g_running[i] = 0;
        }
    }

    shared_lock();
    log_line("exit");
    shared_unlock();

    shared_close();
    fclose(g_log);
#ifdef _WIN32
    g_cleanup_done = true;
#endif
    return 0;
}