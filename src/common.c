/* common.c - helpers shared by every Rover Core program. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rover.h"

uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

rover_shm_t *rover_shm_map(int *created)
{
    int fd = shm_open(SHM_NAME, O_RDWR | O_CREAT, 0666);
    if (fd < 0) { perror("shm_open " SHM_NAME); return NULL; }
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size < (off_t)sizeof(rover_shm_t)) {
        if (ftruncate(fd, sizeof(rover_shm_t)) < 0) { perror("ftruncate"); close(fd); return NULL; }
    }
    rover_shm_t *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { perror("mmap"); return NULL; }
    if (created) *created = 0;
    if (s->magic != ROVER_MAGIC || s->version != ROVER_VERSION) {
        memset(s, 0, sizeof(*s));
        s->magic = ROVER_MAGIC;
        s->version = ROVER_VERSION;
        if (created) *created = 1;
    }
    return s;
}
