#include "../view/g2/viewer_session.h"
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
    char root[] = "/tmp/analog-session-XXXXXX";
    assert(mkdtemp(root));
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
