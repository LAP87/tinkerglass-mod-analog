#ifndef G2_VIEWER_SESSION_H
#define G2_VIEWER_SESSION_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <linux/magic.h>
#include <sys/vfs.h>
#endif

/* Keep the existing NTSC default for missing or unrecognized settings. */
static inline const char *g2v_standard_arg(const char *value)
{
    if (!strcmp(value, "auto")) return "--auto";
    if (!strcmp(value, "pal")) return "--pal";
    return "--ntsc";
}

/* This is the viewer's own access check. A shell's permissions are independent.
 * Unlink the scratch file before writing so a stopped viewer leaves no data. */
static inline int g2v_check_write(int fd)
{
    char name[64];
    int f = -1;
    for (int i = 0; i < 4; ++i) {
        snprintf(name, sizeof name, ".probe-%ld-%d", (long)getpid(), i);
        f = openat(fd, name, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        if (f >= 0 || errno != EEXIST) break;
    }
    if (f < 0) return -1;
    int rc = unlinkat(fd, name, 0);
    if (rc == 0) {
        ssize_t n;
        do { n = write(f, "x", 1); } while (n < 0 && errno == EINTR);
        if (n == 0) errno = EIO;
        if (n != 1) rc = -1;
    }
    int saved = errno;
    if (close(f) < 0 && rc == 0) return -1;
    if (rc < 0) errno = saved;
    return rc;
}

/* The command, status and canvas belong to one viewer invocation. A second
 * launch must never stop the first receiver or display its last picture. */
static inline int g2v_session_acquire(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int saved;
#ifdef __ANDROID__
    struct statfs fs;
    if (fstatfs(fd, &fs) < 0) goto failed;
    if (fs.f_type != TMPFS_MAGIC) { errno = EXDEV; goto failed; }
#endif
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) goto failed;
    if (g2v_check_write(fd) < 0) goto failed;
    const char *files[] = {"analog.cmd", "analog.status", "sdr-canvas.shm"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        if (unlinkat(fd, files[i], 0) < 0 && errno != ENOENT) goto failed;
    return fd;
failed:
    saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

static inline int g2v_daemon_finished(pid_t pid, int *status)
{
    pid_t r;
    do { r = waitpid(pid, status, WNOHANG); } while (r < 0 && errno == EINTR);
    return r == pid || (r < 0 && errno == ECHILD);
}

/* Opening or mapping the canvas (2/3) and failing to execute the receiver
 * (127) are local failures. Waiting for USB to reappear cannot fix them. */
static inline int g2v_local_start_error(int status)
{
    if (!WIFEXITED(status)) return 0;
    int code = WEXITSTATUS(status);
    return code == 2 || code == 3 || code == 127;
}
#endif
