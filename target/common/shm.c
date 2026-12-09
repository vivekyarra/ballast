/* shm.c - shared memory and time helpers (QNX 8.0 and Linux). */
#include "ballast.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>

bl_shm_t *bl_shm_open(int create)
{
    int flags = O_RDWR | (create ? O_CREAT : 0);
    int fd = shm_open(BL_SHM_NAME, flags, 0660);
    if (fd < 0) { perror("shm_open " BL_SHM_NAME); return NULL; }
    if (create && ftruncate(fd, (off_t)sizeof(bl_shm_t)) < 0) {
        perror("ftruncate"); close(fd); return NULL;
    }
    void *p = mmap(NULL, sizeof(bl_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return NULL; }
    bl_shm_t *s = p;
    if (create) {
        memset(s, 0, sizeof *s);
        s->magic = BL_MAGIC;
        s->version = BL_VERSION;
        atomic_store(&s->mode, BL_MODE_BYPASS);
        s->soc = 0.6f;
        for (int i = 0; i < BL_MAX_RACKS; i++)
            snprintf(s->racks[i].label, sizeof s->racks[i].label, "RACK-%02d", i);
    } else if (s->magic != BL_MAGIC || s->version != BL_VERSION) {
        fprintf(stderr, "ballast: shared memory not initialised (start ballast-plant first)\n");
        munmap(p, sizeof(bl_shm_t));
        return NULL;
    }
    return s;
}

void bl_shm_close(bl_shm_t *s) { if (s) munmap(s, sizeof *s); }

double bl_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void bl_sleep_until(double t_s)
{
    struct timespec ts;
    ts.tv_sec = (time_t)t_s;
    ts.tv_nsec = (long)((t_s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
}
