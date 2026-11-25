/* Headless snapshot consumer for both viewer builds. */
#include "process_manager.h"
#include "ipc.h"
#include <errno.h>
#include <poll.h>
#include <unistd.h>

int viewer_headless_main(int snapshot_fd, int close_fd)
{
    if (snapshot_fd < 0 || close_fd < 0) return 2;
    if (ipc_send_viewer_ready(close_fd) != IPC_OK) return 1;
    for (;;) {
        struct pollfd p = {.fd = snapshot_fd, .events = POLLIN};
        int r = poll(&p, 1, -1);
        if (r < 0) { if (errno == EINTR) continue; return 1; }
        if (!(p.revents & (POLLIN | POLLHUP))) {
            if (p.revents & (POLLERR | POLLNVAL)) return 1;
            continue;
        }
        Snapshot s;
        r = ipc_recv_snapshot(snapshot_fd, &s);
        if (r == IPC_EOF) return 0;
        if (r == IPC_ERROR) return 1;
    }
}

#ifndef OLIVE_OPENGL_VIEWER
int viewer_main(int snapshot_fd, int close_fd)
{
    return viewer_headless_main(snapshot_fd, close_fd);
}
#endif
