#ifndef G2_VIEWER_SESSION_H
#define G2_VIEWER_SESSION_H
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

/* The command, status and canvas belong to one viewer invocation. A second
 * launch must never stop the first receiver or display its last picture. */
static inline int g2v_session_acquire(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) goto failed;
    const char *files[] = {"analog.cmd", "analog.status", "sdr-canvas.shm"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        if (unlinkat(fd, files[i], 0) < 0 && errno != ENOENT) goto failed;
    return fd;
failed:
    close(fd);
    return -1;
}

static inline int g2v_daemon_finished(pid_t pid, int *status)
{
    pid_t r;
    do { r = waitpid(pid, status, WNOHANG); } while (r < 0 && errno == EINTR);
    return r == pid || (r < 0 && errno == ECHILD);
}
#endif
