/* Tests the C wrapper when memory runs out: what the caller is told must be what happened. It
   includes the wrapper with malloc and realloc replaced by ones that fail on request, and runs
   each operation with its first, second, ... allocation failing, until none is left to fail.
   Run by tools/memory_test.sh, in a new folder that is its working directory. */

#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/wait.h>

static long allowed = -1;      /* allocations before they fail; -1 for no limit */
static int once = 0;           /* only the one fails, not those after it */
static int refused = 0;

static int refuse(void) {
    if (allowed < 0) return 0;
    if (allowed > 0) { allowed--; return 0; }
    if (once) allowed = -1;
    refused = 1;
    return 1;
}
static void *test_malloc(size_t n) { return refuse() ? 0 : malloc(n); }
static void *test_realloc(void *p, size_t n) { return refuse() ? 0 : realloc(p, n); }

#define malloc test_malloc
#define realloc test_realloc
#include SILICA_FS_C
#undef malloc
#undef realloc

enum { FILES = 150 };

/* Runs an operation; 1 when the caller is told that it worked. */
static int call(int64_t op, int64_t a, const char *path) {
    char args[4096];
    silica_fs_bytes r;
    int n = path ? snprintf(args, sizeof args, "%zu:%s", strlen(path), path) : 0, told = 0;
    (void)silica_fs_op(op, a, -1, 0, (const uint8_t *)args, (uint64_t)n);
    r = silica_fs_take(7);
    /* 1:7 is the id, then the op of one or two digits, then 1:0 for ok. */
    if (r.text_ptr != 0) {
        const char *p = (const char *)r.text_ptr + 3;
        p = memchr(p, ':', 4) + 1 + (p[0] - '0');
        told = memcmp(p, "1:0", 3) == 0;
    }
    free((void *)r.text_ptr);
    return told;
}

static int free_descriptor(void) {
    int fd = dup(0);
    close(fd);
    return fd;
}

/* One operation, short of memory. 0 all well, 1 not, 2 all well and nothing was refused. */
static int trial(int which, long k, int one) {
    struct stat st;
    int told, happened, names = 0, fd;
    char name[32];
    if (which > 0 && !call(OP_WALK_ENTER, 0, "full")) return 1;
    snprintf(name, sizeof name, "made%d-%ld", one, k);
    fd = free_descriptor();
    once = one;
    allowed = k;
    switch (which) {
    case 0: told = call(OP_WALK_ENTER, 0, "full"); happened = depth == 1; break;
    case 1: told = call(OP_WALK_ENTER, 0, "sub"); happened = depth == 2; break;
    case 2: told = call(OP_WALK_BATCH, 1, 0); happened = levels[0].next > 0; break;
    case 3: told = call(OP_WALK_LEAVE, 0, 0); happened = depth == 0; break;
    case 4: told = call(OP_MAKE_DIR, 0700, name); happened = stat(name, &st) == 0; break;
    case 5: told = call(OP_TOUCH, 15, name); happened = stat(name, &st) == 0; break;
    default: told = call(OP_WALK_END, 0, 0); happened = depth == 0; break;
    }
    allowed = -1;
    if (told != happened) return 1;
    if (which <= 1 && !told && free_descriptor() != fd) return 1;
    if (which == 2) {
        /* Every name is still given once. */
        if (told) names = (int)value;
        do { if (!call(OP_WALK_BATCH, 0, 0)) return 1; names += (int)value; } while (value > 0);
        if (names != FILES + 1) return 1;
    }
    return refused ? 0 : 2;
}

int main(void) {
    static const char *names[] = { "walk_enter", "walk_enter, inside", "walk_batch", "walk_leave", "make_dir", "touch", "walk_end" };
    char path[300], tail[200];
    int which, one, bad = 0, i;
    memset(tail, 'n', sizeof tail);
    tail[sizeof tail - 1] = 0;
    if (mkdir("full", 0700) != 0 || mkdir("full/sub", 0700) != 0) { perror("memory_test"); return 1; }
    for (i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "full/%d%s", i, tail);
        close(open(path, O_WRONLY | O_CREAT | O_EXCL, 0600));
    }
    for (which = 0; which < 7; which++) for (one = 0; one < 2; one++) {
        long k;
        int status = 0, trials = 0;
        for (k = 0; k < 10000; k++) {
            pid_t child;
            fflush(stdout);
            child = fork();
            if (child == 0) _exit(trial(which, k, one));
            if (child < 0 || waitpid(child, &status, 0) < 0) { perror("memory_test"); return 1; }
            if (WIFEXITED(status) && WEXITSTATUS(status) == 2) break;
            trials++;
            if (status != 0) { printf("FAIL %s: allocation %ld%s\n", names[which], k, one ? " only" : " on"); bad = 1; }
        }
        if (trials == 0 || k == 10000) { printf("FAIL %s: nothing was tried\n", names[which]); bad = 1; }
        else printf("ran  %s: %d failed allocations (%s)\n", names[which], trials, one ? "one" : "all from one on");
    }
    return bad;
}
