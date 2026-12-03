#include "shared.h"

#include <string.h>
#include <string>

static const uint32_t MAGIC = 0x4C414233;   // "LAB3"
static SharedData *g_data = nullptr;

SharedData *shared_data() { return g_data; }

#ifdef _WIN32
/* ===================== WINDOWS ===================== */
#include <windows.h>

static HANDLE g_mutex = NULL;
static HANDLE g_mapping = NULL;

void shared_lock()
{
    /* WAIT_ABANDONED: прежний владелец умер, не отпустив замок. Замок всё равно наш. */
    WaitForSingleObject(g_mutex, INFINITE);
}

void shared_unlock() { ReleaseMutex(g_mutex); }

bool shared_open(const char *name)
{
    std::string mtx = std::string("Local\\") + name + "_mutex";
    std::string shm = std::string("Local\\") + name + "_shm";

    g_mutex = CreateMutexA(NULL, FALSE, mtx.c_str());     /* создать или открыть */
    if (!g_mutex) return false;

    shared_lock();
    g_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                   0, sizeof(SharedData), shm.c_str());
    if (!g_mapping) { shared_unlock(); return false; }
    g_data = (SharedData *)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS,
                                         0, 0, sizeof(SharedData));
    if (!g_data) { shared_unlock(); return false; }

    if (g_data->magic != MAGIC) {                          /* мы первые */
        memset(g_data, 0, sizeof *g_data);
        g_data->magic = MAGIC;
    }
    g_data->attached++;
    shared_unlock();
    return true;
}

void shared_close()
{
    if (!g_data) return;
    shared_lock();
    g_data->attached--;
    shared_unlock();
    UnmapViewOfFile(g_data);
    CloseHandle(g_mapping);
    CloseHandle(g_mutex);
    g_data = nullptr;
}

#else
/* ===================== POSIX ===================== */
#include <fcntl.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static sem_t *g_sem = SEM_FAILED;
static std::string g_shm_name;

void shared_lock()
{
    while (sem_wait(g_sem) != 0) { /* EINTR - пробуем снова */ }
}

void shared_unlock() { sem_post(g_sem); }

bool shared_open(const char *name)
{
    std::string sem_name = std::string("/") + name + "_sem";
    g_shm_name = std::string("/") + name + "_shm";

    g_sem = sem_open(sem_name.c_str(), O_CREAT, 0600, 1);   /* 1 = свободен */
    if (g_sem == SEM_FAILED) return false;

    shared_lock();
    int fd = shm_open(g_shm_name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) { shared_unlock(); return false; }
    if (ftruncate(fd, sizeof(SharedData)) != 0) { close(fd); shared_unlock(); return false; }
    void *p = mmap(NULL, sizeof(SharedData), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);                                              /* отображение остаётся */
    if (p == MAP_FAILED) { shared_unlock(); return false; }
    g_data = (SharedData *)p;

    if (g_data->magic != MAGIC) {                           /* мы первые */
        memset(g_data, 0, sizeof *g_data);
        g_data->magic = MAGIC;
    }
    g_data->attached++;
    shared_unlock();
    return true;
}

void shared_close()
{
    if (!g_data) return;
    shared_lock();
    g_data->attached--;
    if (g_data->attached <= 0)
        shm_unlink(g_shm_name.c_str());       /* последний - удаляет имя */
    shared_unlock();
    munmap(g_data, sizeof(SharedData));
    sem_close(g_sem);                         /* sem_unlink НЕ вызываем */
    g_data = nullptr;
}
#endif