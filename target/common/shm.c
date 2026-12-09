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

int bl_shm_reattached = 0;

/* create=1 (ballast-plant only): create the segment or, if a valid one already exists
 * (the plant was restarted by SLM while the recorder, controller and gateway kept running),
 * re-attach to it WITHOUT clearing it, so live readers never see their state wiped. */
bl_shm_t *bl_shm_open(int create)
{
    int fresh = 0, fd;
    bl_shm_reattached = 0;
    if (create) {
        fd = shm_open(BL_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0660);
        if (fd >= 0) fresh = 1;
        else if (errno == EEXIST) fd = shm_open(BL_SHM_NAME, O_RDWR, 0660);
    } else {
        fd = shm_open(BL_SHM_NAME, O_RDWR, 0660);
    }
    if (fd < 0) { perror("shm_open " BL_SHM_NAME); return NULL; }
    if (create) {
        struct stat st;
        if (fstat(fd, &st) < 0 || (size_t)st.st_size != sizeof(bl_shm_t)) {
            if (ftruncate(fd, (off_t)sizeof(bl_shm_t)) < 0) { perror("ftruncate"); close(fd); return NULL; }
            fresh = 1;
        }
    }
    void *p = mmap(NULL, sizeof(bl_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return NULL; }
    bl_shm_t *s = p;
    int valid = s->magic == BL_MAGIC && s->version == BL_VERSION;
    if (create && !fresh && valid) {
        bl_shm_reattached = 1;
        fprintf(stderr, "ballast: re-attached to existing /ballast (state kept for live readers)\n");
    } else if (create) {
        memset(s, 0, sizeof *s);
        s->version = BL_VERSION;
        atomic_store(&s->mode, BL_MODE_BYPASS);
        s->soc = 0.6f;
        s->pmu_ctl_probe = -1;
        for (int i = 0; i < BL_MAX_RACKS; i++)
            snprintf(s->racks[i].label, sizeof s->racks[i].label, "RACK-%02d", i);
        atomic_thread_fence(memory_order_release);
        s->magic = BL_MAGIC;                     /* last: readers check it */
    } else if (!valid) {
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
