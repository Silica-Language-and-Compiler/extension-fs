/*
   Copyright 2026 extension-fs contributors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/

/* The C wrapper of extension-fs (the FFI wrapper specification's "Fifi" form): the system
   calls that change the file system. SPEC.md §3.4 is the list of operations. No decision about
   what to change is made here, and only the operations whose job it is overwrite or remove
   anything; everything else that makes a file fails when the name is taken.

     silica_fs_op(op, a, b, c, args_ptr, args_len) -> { tag, value, error_code }
         runs one operation and keeps its reply in memory of the calling thread. The paths
         are in args, one field each (see below).
     silica_fs_take(id) -> string
         hands that reply to Silica as a malloc'd span, which the runtime copies, zeroes and
         frees.

   A field is <decimal length>:<bytes>. A reply is seven fields: id, op, tag (0 ok, 1 error),
   value, error_code (errno), error_name ("ENOENT"), error_text (strerror's). Then come the
   operation's own fields. Every FFI worker runs on a thread of its own, so the thread-local
   state, the walk's open folders included, belongs to one worker. */

#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1
#define _FILE_OFFSET_BITS 64

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <unistd.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/resource.h>
#ifdef __APPLE__
#include <copyfile.h>
#define ATIME(st) ((st).st_atimespec)
#define MTIME(st) ((st).st_mtimespec)
#else
#include <sys/xattr.h>
#define ATIME(st) ((st).st_atim)
#define MTIME(st) ((st).st_mtim)
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

enum {
    OP_MAKE_DIR = 1, OP_UNLINK, OP_RMDIR, OP_RENAME, OP_RENAME_NEW, OP_HARD_LINK, OP_SYMLINK,
    OP_CHMOD, OP_CHOWN, OP_SET_TIMES, OP_MAKE_NODE, OP_WRITABLE, OP_COPY_NEW, OP_COPY_OVER,
    OP_COPY_LINK, OP_COPY_NODE, OP_COPY_ATTRS, OP_WALK_START, OP_WALK_STAT, OP_WALK_ENTER,
    OP_WALK_BATCH, OP_WALK_LEAVE, OP_WALK_REMOVE, OP_WALK_END, OP_TOUCH
};

typedef struct silica_fs_tagged {
    int64_t tag;
    int64_t value;
    int64_t error_code;
} silica_fs_tagged;

typedef struct silica_fs_bytes {
    int64_t tag;
    const uint8_t *text_ptr;
    uint64_t text_len;
    int64_t error_code;
} silica_fs_bytes;

typedef struct buffer {
    char *at;
    size_t len;
    size_t cap;
    int failed;
} buffer;

/* An open folder, its names (each ended by a NUL), and where the next batch starts. */
typedef struct level {
    int fd;
    buffer names;
    size_t next;
} level;

/* The last operation: its number, value, errno (0 when it worked) and fields. */
static __thread int64_t last_op = 0;
static __thread int64_t value = 0;
static __thread int error = 0;
static __thread buffer payload;

/* The reply being built. Its first bytes are set aside before an operation acts. */
static __thread buffer reply;

/* The walk. */
static __thread level *levels;
static __thread size_t depth;
static __thread size_t room;

/* The walk before the last operation, to go back to when its reply cannot be given. */
static __thread size_t depth_before;
static __thread size_t next_before;

/* ---- fields ---- */

/* Makes room for n more bytes. */
static void reserve(buffer *b, size_t n) {
    size_t cap = b->cap ? b->cap : 1024;
    char *grown;
    if (b->failed || b->len + n <= b->cap) return;
    while (cap < b->len + n) cap *= 2;
    grown = (char *)realloc(b->at, cap);
    if (grown == 0) { b->failed = 1; return; }
    b->at = grown;
    b->cap = cap;
}

static void put(buffer *b, const void *bytes, size_t n) {
    reserve(b, n);
    if (b->failed) return;
    if (n > 0) memcpy(b->at + b->len, bytes, n);
    b->len += n;
}

static void field(buffer *b, const char *s) {
    char head[32];
    size_t n = strlen(s);
    put(b, head, (size_t)snprintf(head, sizeof head, "%zu:", n));
    put(b, s, n);
}

static void field_int(buffer *b, int64_t v) {
    char text[32];
    snprintf(text, sizeof text, "%lld", (long long)v);
    field(b, text);
}

/* The field at *at, as a C string in memory of its own, and *at moved past it. NULL, with errno
   set, when there is none, or it holds a NUL byte, which no path can. */
static char *take_field(const char **at, const char *end) {
    const char *p = *at;
    size_t n = 0;
    char *out;
    if (p == end) { errno = EINVAL; return 0; }
    while (p < end && *p >= '0' && *p <= '9' && n < (size_t)1 << 40) n = n * 10 + (size_t)(*p++ - '0');
    if (p == end || *p != ':' || p == *at || (size_t)(end - p - 1) < n || memchr(p + 1, 0, n) != 0) {
        errno = EINVAL;
        return 0;
    }
    out = (char *)malloc(n + 1);
    if (out == 0) { errno = ENOMEM; return 0; }
    memcpy(out, p + 1, n);
    out[n] = 0;
    *at = p + 1 + n;
    return out;
}

/* ---- errors ---- */

static const char *errno_name(int code) {
    switch (code) {
    case 0: return "";
#define NAME(e) case e: return #e;
    NAME(EPERM) NAME(ENOENT) NAME(EINTR) NAME(EIO) NAME(ENXIO) NAME(EBADF) NAME(EAGAIN)
    NAME(ENOMEM) NAME(EACCES) NAME(EFAULT) NAME(EBUSY) NAME(EEXIST) NAME(EXDEV) NAME(ENODEV)
    NAME(ENOTDIR) NAME(EISDIR) NAME(EINVAL) NAME(ENFILE) NAME(EMFILE) NAME(ENOTTY)
    NAME(ETXTBSY) NAME(EFBIG) NAME(ENOSPC) NAME(ESPIPE) NAME(EROFS) NAME(EMLINK) NAME(EPIPE)
    NAME(ENAMETOOLONG) NAME(ENOTEMPTY) NAME(ELOOP) NAME(EDQUOT) NAME(ESTALE) NAME(EOVERFLOW)
    NAME(ENOSYS) NAME(ENOTSUP)
#if EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP: return "ENOTSUP";
#endif
#undef NAME
    default: return "OTHER";
    }
}

/* Records a failure; only the first of an operation counts. */
static void fail(int code) {
    if (error == 0) error = code == 0 ? EIO : code;
}

static void done(int r) {
    if (r != 0) fail(errno);
}

/* rmdir may say EEXIST for a folder that is not empty. */
static void done_rmdir(int r) {
    if (r != 0) fail(errno == EEXIST ? ENOTEMPTY : errno);
}

/* ---- names and modes ---- */

static void do_make_dir(const char *path, int64_t mode, int64_t mask) {
    struct stat st;
    mode_t old = 0;
    int r;
    if (mask >= 0) old = umask((mode_t)mask);
    r = mkdir(path, (mode_t)mode);
    if (r != 0) fail(errno);
    if (mask >= 0) umask(old);
    if (r != 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) value = 1;
}

static int rename_new(const char *p, const char *q) {
    struct stat st;
#ifdef __APPLE__
    if (renamex_np(p, q, RENAME_EXCL) == 0) return 0;
#else
    if (renameat2(AT_FDCWD, p, AT_FDCWD, q, 1 /* RENAME_NOREPLACE */) == 0) return 0;
#endif
    if (errno != ENOTSUP && errno != EOPNOTSUPP && errno != EINVAL && errno != ENOSYS) return -1;
    /* The file system cannot do it in one step (or EINVAL means something else). */
    if (lstat(q, &st) == 0) { errno = EEXIST; return -1; }
    return rename(p, q);
}

/* flags: 1 follow a symbolic link, 2 leave the file alone when its bits are right already. */
static void do_chmod(const char *path, int64_t mode, int64_t bits, int64_t flags) {
    int follow = (flags & 1) != 0;
    struct stat st;
    mode_t want = (mode_t)mode & 07777;
    if ((bits & 07777) != 07777 || (flags & 2)) {
        mode_t have;
        if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) { fail(errno); return; }
        have = st.st_mode & 07777;
        want = (have & ~(mode_t)bits) | ((mode_t)mode & (mode_t)bits & 07777);
        value = have;
        if ((flags & 2) && want == have) return;
    }
    if ((follow ? chmod(path, want) : fchmodat(AT_FDCWD, path, want, AT_SYMLINK_NOFOLLOW)) != 0) {
        fail(!follow && (errno == EOPNOTSUPP || errno == ENOSYS) ? ENOTSUP : errno);
        return;
    }
    value = (follow ? stat(path, &st) : lstat(path, &st)) == 0 ? (int64_t)(st.st_mode & 07777) : (int64_t)want;
}

static struct timespec spec(int64_t ns) {
    struct timespec t;
    t.tv_sec = (time_t)(ns / 1000000000LL);
    t.tv_nsec = (long)(ns % 1000000000LL);
    if (t.tv_nsec < 0) { t.tv_nsec += 1000000000L; t.tv_sec -= 1; }
    return t;
}

static void do_set_times(const char *path, int64_t atime, int64_t mtime, int64_t follow) {
    struct timespec t[2];
    t[0] = spec(atime);
    t[1] = spec(mtime);
    done(utimensat(AT_FDCWD, path, t, follow ? 0 : AT_SYMLINK_NOFOLLOW));
}

/* The one field of :touch and the copies: the step that failed. */
static void fail_at(const char *step, int code) {
    if (error != 0) return;
    fail(code);
    field(&payload, step);
}

/* flags: 1 set the access time, 2 the modification time, 4 make the file if there is none, 8
   follow a symbolic link, 16 to atime and mtime instead of now. The system's own "now" is
   allowed to whoever may write the file; other times, or only one of the two, to its owner.
   A file that is there is not opened, so a fifo is not waited on. */
static void do_touch(const char *path, int64_t flags, int64_t atime, int64_t mtime) {
    struct timespec t[2];
    int at_flags = (flags & 8) ? 0 : AT_SYMLINK_NOFOLLOW, fd;
    t[0] = spec(atime);
    t[1] = spec(mtime);
    if (!(flags & 16)) t[0].tv_nsec = t[1].tv_nsec = UTIME_NOW;
    if (!(flags & 1)) t[0].tv_nsec = UTIME_OMIT;
    if (!(flags & 2)) t[1].tv_nsec = UTIME_OMIT;
    if (utimensat(AT_FDCWD, path, t, at_flags) == 0) return;
    if (errno != ENOENT || !(flags & 4)) { fail(errno); return; }
    fd = open(path, O_WRONLY | O_CREAT | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | ((flags & 8) ? 0 : O_NOFOLLOW), 0666);
    if (fd < 0) { fail_at("create", errno); return; }
    value = 1;
    done(futimens(fd, t));
    close(fd);
}

static void do_make_node(const char *path, int64_t mode, int64_t dev, int64_t letter) {
    mode_t m = (mode_t)mode & 07777;
    switch (letter) {
    case 'p': done(mkfifo(path, m)); break;
    case 's': done(mknod(path, m | S_IFSOCK, 0)); break;
    case 'c': done(mknod(path, m | S_IFCHR, (dev_t)dev)); break;
    case 'b': done(mknod(path, m | S_IFBLK, (dev_t)dev)); break;
    default: fail(EINVAL); break;
    }
}

/* ---- copies ---- */

static int all_zero(const char *p, size_t n) {
    return n > 0 && p[0] == 0 && memcmp(p, p + 1, n - 1) == 0;
}

/* Writes n bytes, or with holes seeks over those that are zero, a block at a time. */
static int write_some(int out, const char *p, size_t n, int holes) {
    while (n > 0) {
        size_t piece = holes && n > 4096 ? 4096 : n;
        if (holes && all_zero(p, piece)) {
            if (lseek(out, (off_t)piece, SEEK_CUR) < 0) return -1;
            p += piece;
            n -= piece;
            continue;
        }
        while (piece > 0) {
            ssize_t w = write(out, p, piece);
            if (w < 0 && errno == EINTR) continue;
            if (w < 0) return -1;
            p += w;
            n -= (size_t)w;
            piece -= (size_t)w;
        }
    }
    return 0;
}

/* flags: 2 empty the target first, 4 copy no bytes, 8 leave holes for blocks of zeros, 16 take
   only a regular file, not through a symbolic link. fresh is whether the target is made (it
   must not exist) or is there already. */
static void do_copy(const char *from, const char *to, int64_t flags, int fresh, int64_t mode) {
    enum { CHUNK = 256 * 1024 };
    struct stat st;
    char *buf = 0;
    int in, out, holes = (flags & 8) != 0;
    /* Without O_NONBLOCK, opening a fifo would wait for a writer. */
    in = open(from, O_RDONLY | O_CLOEXEC | ((flags & 16) ? O_NOFOLLOW | O_NONBLOCK : 0));
    if (in < 0) { fail_at("open", errno); return; }
    if ((flags & 16) && (fstat(in, &st) != 0 || !S_ISREG(st.st_mode))) {
        fail_at("open", EINVAL);
        close(in);
        return;
    }
    if (fresh) out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (mode_t)mode);
    else out = open(to, O_WRONLY | O_CLOEXEC | ((flags & 2) ? O_TRUNC : 0));
    if (out < 0) { fail_at("create", errno); close(in); return; }
    if (!(flags & 4) && (buf = (char *)malloc(CHUNK)) == 0) fail_at("read", ENOMEM);
    while (buf != 0) {
        ssize_t r = read(in, buf, CHUNK);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { fail_at("read", errno); break; }
        if (r == 0) {
            off_t end = holes ? lseek(out, 0, SEEK_CUR) : 0;
            if (holes && (end < 0 || ftruncate(out, end) != 0)) fail_at("write", errno);
            break;
        }
        if (write_some(out, buf, (size_t)r, holes) != 0) { fail_at("write", errno); break; }
        value += r;
    }
    free(buf);
    close(in);
    /* A full disk or a broken network mount may show only here. */
    if (close(out) != 0) fail_at("write", errno);
}

static void do_copy_link(const char *from, const char *to) {
    char target[PATH_MAX + 1];
    ssize_t n = readlink(from, target, sizeof target - 1);
    if (n < 0) { fail(errno); return; }
    target[n] = 0;
    done(symlink(target, to));
}

static void do_copy_node(const char *from, const char *to) {
    struct stat st;
    if (lstat(from, &st) != 0) { fail(errno); return; }
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) { fail(EINVAL); return; }
    if (S_ISFIFO(st.st_mode)) done(mkfifo(to, 0600));
    else done(mknod(to, (st.st_mode & S_IFMT) | 0600, st.st_rdev));
}

static void copy_xattrs(const char *from, const char *to) {
#ifdef __APPLE__
    copyfile(from, to, 0, COPYFILE_ACL | COPYFILE_XATTR | COPYFILE_NOFOLLOW);
#else
    char *names = (char *)malloc(65536), *data = (char *)malloc(65536), *name;
    ssize_t n = names && data ? llistxattr(from, names, 65536) : 0;
    if (n > 0) {
        for (name = names; name < names + n; name += strlen(name) + 1) {
            ssize_t v = lgetxattr(from, name, data, 65536);
            if (v >= 0) (void)lsetxattr(to, name, data, (size_t)v, 0);
        }
    }
    free(names);
    free(data);
#endif
}

/* As GNU mv: an owner or an extended attribute that cannot be kept is let go, but then the
   set-user-ID and set-group-ID bits are too; a mode or a time that cannot is an error. */
static void do_copy_attrs(const char *from, const char *to) {
    struct stat st;
    struct timespec times[2];
    mode_t mode;
    if (lstat(from, &st) != 0) { fail(errno); return; }
    mode = st.st_mode & 07777;
    if (lchown(to, st.st_uid, st.st_gid) != 0) {
        mode &= ~(mode_t)06000;
        (void)!lchown(to, (uid_t)-1, st.st_gid);
    }
    /* copyfile opens its files, which on a fifo would wait for a writer. */
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) copy_xattrs(from, to);
    if (!S_ISLNK(st.st_mode)) done(chmod(to, mode));
    times[0] = ATIME(st);
    times[1] = MTIME(st);
    done(utimensat(AT_FDCWD, to, times, AT_SYMLINK_NOFOLLOW));
}

/* ---- the walk ----

   A folder that is entered stays open until it is left, and every name is looked up in the
   innermost open folder (at first, the working directory). Nothing below an operand is ever
   reached through a path, so swapping a folder for a symbolic link during a walk cannot send
   it elsewhere. Folders are opened with O_NOFOLLOW, and unlinkat never follows a link. */

static int here(void) {
    return depth > 0 ? levels[depth - 1].fd : AT_FDCWD;
}

static void field_id(const struct stat *st) {
    char text[64];
    snprintf(text, sizeof text, "%lld:%llu", (long long)st->st_dev, (unsigned long long)st->st_ino);
    field(&payload, text);
}

static const char *kind(mode_t mode) {
    if (S_ISREG(mode)) return "f";
    if (S_ISDIR(mode)) return "d";
    if (S_ISLNK(mode)) return "l";
    if (S_ISFIFO(mode)) return "p";
    if (S_ISSOCK(mode)) return "s";
    if (S_ISBLK(mode)) return "b";
    if (S_ISCHR(mode)) return "c";
    return "u";
}

/* Eight fields. Where st is NULL, code is the errno of the stat that failed. */
static void entry(const char *name, const struct stat *st, int code, int64_t access) {
    int locked = st != 0 && access == 1 && !S_ISLNK(st->st_mode)
        && faccessat(here(), name, W_OK, AT_EACCESS) != 0 && errno == EACCES;
    field(&payload, name);
    field(&payload, st != 0 ? kind(st->st_mode) : "!");
    field_int(&payload, st != 0 && st->st_size == 0);
    field_int(&payload, st != 0 ? (int64_t)st->st_dev : 0);
    if (st != 0) field_id(st);
    else field(&payload, "");
    field_int(&payload, locked);
    field(&payload, errno_name(code));
    field(&payload, code == 0 ? "" : strerror(code));
}

static void do_walk_start(void) {
    struct stat root;
    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) == 0) {
        rlim_t want = 10240;   /* macOS refuses more than OPEN_MAX, which is 10240 */
        if (files.rlim_max != RLIM_INFINITY && files.rlim_max < want) want = files.rlim_max;
        if (files.rlim_cur != RLIM_INFINITY && files.rlim_cur < want) {
            files.rlim_cur = want;
            setrlimit(RLIMIT_NOFILE, &files);
        }
    }
    if (lstat("/", &root) != 0) { fail(errno); return; }
    field_id(&root);
}

static void do_walk_stat(const char *path, int64_t access) {
    struct stat st;
    if (fstatat(here(), path, &st, AT_SYMLINK_NOFOLLOW) != 0) { fail(errno); return; }
    entry(path, &st, 0, access);
}

/* Every name in the folder fd but "." and "..", into names. 0, or an errno value. */
static int read_names(int fd, buffer *names) {
    struct dirent *e;
    DIR *d;
    int code, copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return errno;
    d = fdopendir(copy);
    if (d == 0) { code = errno; close(copy); return code; }
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (e == 0) break;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        put(names, e->d_name, strlen(e->d_name) + 1);
    }
    code = errno;
    closedir(d);
    return names->failed ? ENOMEM : code;
}

static void do_walk_enter(const char *path) {
    struct stat st;
    level l;
    int code;
    memset(&l, 0, sizeof l);
    if (depth == room) {
        size_t more = room ? room * 2 : 64;
        level *grown = (level *)realloc(levels, more * sizeof *grown);
        if (grown == 0) { fail(ENOMEM); return; }
        levels = grown;
        room = more;
    }
    l.fd = openat(here(), path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (l.fd < 0) { fail(errno); return; }
    code = fstat(l.fd, &st) == 0 ? read_names(l.fd, &l.names) : errno;
    if (code != 0) { close(l.fd); free(l.names.at); fail(code); return; }
    levels[depth++] = l;
    value = l.names.len == 0 ? 0 : 1;
    field_id(&st);
}

static void do_walk_batch(int64_t access) {
    struct stat st;
    level *l;
    if (depth == 0) { fail(EINVAL); return; }
    l = &levels[depth - 1];
    for (; value < 64 && l->next < l->names.len; value++) {
        const char *name = l->names.at + l->next;
        l->next += strlen(name) + 1;
        if (fstatat(l->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) entry(name, &st, 0, access);
        else entry(name, 0, errno, access);
    }
}

static void do_walk_leave(void) {
    if (depth == 0) { fail(EINVAL); return; }
    depth--;
    close(levels[depth].fd);
    free(levels[depth].names.at);
    value = (int64_t)depth;
}

static void do_walk_remove(const char *path, int64_t folder) {
    if (folder == 1) done_rmdir(unlinkat(here(), path, AT_REMOVEDIR));
    else done(unlinkat(here(), path, 0));
}

/* ---- the entry points ---- */

static void run(int64_t op, int64_t a, int64_t b, int64_t c, const char *args, size_t len) {
    const char *end = args + len;
    char *p = 0, *q = 0;
    int paths = 1;
    switch (op) {
    case OP_WALK_START: case OP_WALK_BATCH: case OP_WALK_LEAVE: case OP_WALK_END:
        paths = 0;
        break;
    case OP_RENAME: case OP_RENAME_NEW: case OP_HARD_LINK: case OP_SYMLINK: case OP_COPY_NEW:
    case OP_COPY_OVER: case OP_COPY_LINK: case OP_COPY_NODE: case OP_COPY_ATTRS:
        paths = 2;
        break;
    default:
        if (op < OP_MAKE_DIR || op > OP_TOUCH) { fail(ENOSYS); return; }
    }
    if (paths >= 1 && (p = take_field(&args, end)) == 0) { fail(errno); return; }
    /* One path or two, as the operation wants: anything else is a mistake, best not acted on. */
    if (paths == 2 && (q = take_field(&args, end)) == 0) fail(errno);
    if (paths > 0 && args != end) fail(EINVAL);
    if (error == 0) switch (op) {
    case OP_MAKE_DIR: do_make_dir(p, a, b); break;
    case OP_UNLINK: done(unlink(p)); break;
    case OP_RMDIR: done_rmdir(rmdir(p)); break;
    case OP_RENAME: done(rename(p, q)); break;
    case OP_RENAME_NEW: done(rename_new(p, q)); break;
    case OP_HARD_LINK: done(linkat(AT_FDCWD, p, AT_FDCWD, q, a == 1 ? AT_SYMLINK_FOLLOW : 0)); break;
    case OP_SYMLINK: done(symlink(p, q)); break;
    case OP_CHMOD: do_chmod(p, a, b, c); break;
    case OP_CHOWN: done(lchown(p, (uid_t)a, (gid_t)b)); break;
    case OP_SET_TIMES: do_set_times(p, a, b, c); break;
    case OP_TOUCH: do_touch(p, a, b, c); break;
    case OP_MAKE_NODE: do_make_node(p, a, b, c); break;
    case OP_WRITABLE: value = access(p, W_OK) == 0; break;
    case OP_COPY_NEW: do_copy(p, q, a, 1, b); break;
    case OP_COPY_OVER: do_copy(p, q, a, 0, 0); break;
    case OP_COPY_LINK: do_copy_link(p, q); break;
    case OP_COPY_NODE: do_copy_node(p, q); break;
    case OP_COPY_ATTRS: do_copy_attrs(p, q); break;
    case OP_WALK_START: do_walk_start(); break;
    case OP_WALK_STAT: do_walk_stat(p, a); break;
    case OP_WALK_ENTER: do_walk_enter(p); break;
    case OP_WALK_BATCH: do_walk_batch(a); break;
    case OP_WALK_LEAVE: do_walk_leave(); break;
    case OP_WALK_REMOVE: do_walk_remove(p, a); break;
    case OP_WALK_END: while (depth > 0) do_walk_leave(); break;
    }
    free(p);
    free(q);
}

/* The walk as it was before the last operation: the folder it entered left again, and the
   names it took put back. */
static void undo_walk(void) {
    while (depth > depth_before) do_walk_leave();
    if (depth > 0 && depth == depth_before) levels[depth - 1].next = next_before;
}

/* An operation never acts and then is reported as failed for want of memory. SMALL bytes hold
   any reply but the two that carry entries, and are set aside before acting, so that a reply
   that cannot be built is of an operation that did nothing; and :walk_batch, whose reply may
   need more, is undone. */
enum { SMALL = 2048 };

silica_fs_tagged silica_fs_op(int64_t op, int64_t a, int64_t b, int64_t c,
                              const uint8_t *args_ptr, uint64_t args_len) {
    silica_fs_tagged r;
    last_op = op;
    value = 0;
    error = 0;
    payload.len = reply.len = 0;
    payload.failed = reply.failed = 0;
    depth_before = depth;
    next_before = depth > 0 ? levels[depth - 1].next : 0;
    reserve(&payload, SMALL);
    reserve(&reply, 2 * SMALL);
    if (payload.failed || reply.failed) fail(ENOMEM);
    else run(op, a, b, c, args_len > 0 ? (const char *)args_ptr : "", (size_t)args_len);
    if (payload.failed) {
        undo_walk();
        value = 0;
        error = ENOMEM;
        payload.len = 0;
    }
    r.tag = error != 0;
    r.value = value;
    r.error_code = error;
    return r;
}

/* The reply to the last operation. The Silica runtime copies the malloc'd span into a Silica
   string, zeroes it and frees it. */
silica_fs_bytes silica_fs_take(int64_t id) {
    silica_fs_bytes r = { 0, 0, 0, 0 };
    reply.len = 0;
    reply.failed = 0;
    field_int(&reply, id);
    field_int(&reply, last_op);
    field_int(&reply, error != 0);
    field_int(&reply, value);
    field_int(&reply, error);
    field(&reply, errno_name(error));
    field(&reply, error == 0 ? "" : strerror(error));
    put(&reply, payload.at, payload.len);
    if (reply.failed) { undo_walk(); r.tag = 1; r.error_code = ENOMEM; return r; }
    r.text_ptr = (const uint8_t *)reply.at;
    r.text_len = (uint64_t)reply.len;
    memset(&reply, 0, sizeof reply);
    return r;
}
