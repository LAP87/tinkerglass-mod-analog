#include <unistd.h>
#include <errno.h>
static int fail_write;
static ssize_t test_write(int fd, const void *data, size_t size)
{
    if (fail_write) {
        errno = fail_write;
        fail_write = 0;
        return -1;
    }
    return write(fd, data, size);
}
#define write test_write
#include "../view/g2/viewer_session.h"
#undef write
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>

static void put(int dir, const char *name)
{
    int f = openat(dir, name, O_WRONLY | O_CREAT, 0600);
    assert(f >= 0);
    close(f);
}

int main(void)
{
    assert(!strcmp(g2v_standard_arg("auto"), "--auto"));
    assert(!strcmp(g2v_standard_arg("ntsc"), "--ntsc"));
    assert(!strcmp(g2v_standard_arg("pal"), "--pal"));
    assert(!strcmp(g2v_standard_arg(""), "--ntsc"));
    assert(!strcmp(g2v_standard_arg("autoX"), "--ntsc"));
    const int exits[] = {0, 2, 3, 4, 5, 127};
    for (unsigned i = 0; i < sizeof exits / sizeof exits[0]; ++i) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) _exit(exits[i]);
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(g2v_local_start_error(status) == (i == 1 || i == 2 || i == 5));
    }
    char root[] = "/tmp/analog-session-XXXXXX";
    assert(mkdtemp(root));
    int dir = open(root, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    put(dir, "analog.status");
    put(dir, "sdr-canvas.shm");
    char alias[128], name[64];
    snprintf(alias, sizeof alias, "%s-alias", root);
    assert(symlink(root, alias) == 0);
    assert(g2v_session_acquire(alias) < 0);
    assert(unlink(alias) == 0);
    snprintf(name, sizeof name, ".probe-%ld-0", (long)getpid());
    put(dir, name);
    for (int i = 0; i < 2; ++i) {
        int err = i ? ENOSPC : EACCES;
        fail_write = err;
        assert(g2v_session_acquire(root) < 0 && errno == err);
        assert(faccessat(dir, "analog.status", F_OK, 0) == 0);
        assert(faccessat(dir, "sdr-canvas.shm", F_OK, 0) == 0);
        assert(faccessat(dir, name, F_OK, 0) == 0);
    }
    fail_write = EINTR;
    int recovered = g2v_session_acquire(root);
    assert(recovered >= 0 && !fail_write);
    close(recovered);
    assert(unlinkat(dir, name, 0) == 0);
    close(dir);
    for (int i = 0; i < 25; i++) {
        int owner = g2v_session_acquire(root);
        assert(owner >= 0);
        assert(faccessat(owner,"analog.cmd",F_OK,0) < 0);
        assert(faccessat(owner,"sdr-canvas.shm",F_OK,0) < 0);
        assert(faccessat(owner,"analog.status",F_OK,0) < 0);
        put(owner,"analog.status");
        put(owner,"analog.cmd");
        put(owner,"sdr-canvas.shm");
        put(owner,"analog.conf");
        pid_t rival = fork();
        assert(rival >= 0);
        if (!rival) {
            close(owner);
            _exit(g2v_session_acquire(root) < 0 ? 0 : 1);
        }
        int status = 0;
        while (!g2v_daemon_finished(rival, &status)) usleep(1000);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(g2v_daemon_finished(rival, &status));
        assert(!faccessat(owner,"analog.cmd",F_OK,0));
        assert(!faccessat(owner,"sdr-canvas.shm",F_OK,0));
        close(owner);
    }
    int final = g2v_session_acquire(root);
    assert(final >= 0 && !unlinkat(final,"analog.conf",0));
    close(final);
    assert(!rmdir(root));
    puts("25 contested launches and restarts passed");
}
