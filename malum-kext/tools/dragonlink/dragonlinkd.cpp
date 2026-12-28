// SPDX-License-Identifier: MIT
/* dragonlinkd: the root half of the menu bar item. Runs malum-share for the user at the screen, with the arguments in
 * link_protocol.hpp and no others. One request at a time; launchd keeps it running. */
#include "link_protocol.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

namespace {

constexpr const char *kTool = "/Library/Dragonlink/malum-share";
constexpr int kToolSeconds = 40; /* the bridge and a change of the card take some seconds */

long long now_ms() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

/* The exit status of the tool, and what it printed on both outputs. */
int run_tool(const dragonlink::Command &c, std::string &text) {
    int out[2];
    if (pipe(out)) return 71;
    const char *argv[] = {kTool, c.args[0], c.args[1], c.args[2], nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    posix_spawn_file_actions_adddup2(&actions, out[1], 2);
    posix_spawn_file_actions_addclose(&actions, out[0]);
    posix_spawn_file_actions_addclose(&actions, out[1]);
    pid_t pid = 0;
    const int err = posix_spawn(&pid, kTool, &actions, nullptr, const_cast<char **>(argv), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(out[1]);
    if (err) {
        close(out[0]);
        text = std::string(kTool) + ": " + strerror(err) + "\n";
        return 69;
    }
    const long long end = now_ms() + kToolSeconds * 1000ll;
    bool late = false;
    for (;;) {
        const long long left = end - now_ms();
        pollfd p{out[0], POLLIN, 0};
        const int r = left > 0 ? poll(&p, 1, static_cast<int>(left)) : 0;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            late = true;
            break;
        }
        char part[1024];
        const ssize_t n = read(out[0], part, sizeof(part));
        if (n <= 0) break;
        if (text.size() + static_cast<size_t>(n) <= dragonlink::kMaxAnswer)
            text.append(part, static_cast<size_t>(n));
    }
    close(out[0]);
    if (late) {
        kill(pid, SIGTERM); /* malum-share takes its steps back */
        text += "no answer in time\n";
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return 71;
    return late ? 75 : WIFEXITED(status) ? WEXITSTATUS(status) : 70;
}

/* Asks the directory, not the client. Any failure means no. */
bool is_admin(uid_t uid) {
    const group *g = getgrnam("admin");
    uuid_t user, admins;
    int member = 0;
    return g && !mbr_uid_to_uuid(uid, user) && !mbr_gid_to_uuid(g->gr_gid, admins) &&
           !mbr_check_membership(user, admins, &member) && member;
}

void serve(int fd) {
    uid_t uid = 0;
    gid_t gid = 0;
    struct stat console {};
    if (getpeereid(fd, &uid, &gid) || stat("/dev/console", &console) ||
        !dragonlink::may_ask(uid, console.st_uid))
        return;
    const timeval limit{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    char request[dragonlink::kMaxRequest];
    size_t size = 0;
    while (size < sizeof(request) && (!size || request[size - 1] != '\n')) {
        const ssize_t n = read(fd, request + size, sizeof(request) - size);
        if (n <= 0) return;
        size += static_cast<size_t>(n);
    }
    std::string text;
    const dragonlink::Command *c = dragonlink::find_command({request, size});
    int status = 64;
    if (c && !dragonlink::may_run(*c, uid, is_admin(uid))) {
        status = 77;
        text = "only an administrator can change this\n";
    } else if (c) {
        status = run_tool(*c, text);
    }
    const std::string answer = std::to_string(status) + "\n" + text;
    for (size_t sent = 0; sent < answer.size();) {
        const ssize_t n = write(fd, answer.data() + sent, answer.size() - sent);
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

} // namespace

int main() {
    if (geteuid()) {
        fputs("dragonlinkd: launchd starts it as root\n", stderr);
        return 77;
    }
    signal(SIGPIPE, SIG_IGN);
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    strlcpy(at.sun_path, dragonlink::kSocket, sizeof(at.sun_path));
    const int s = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(dragonlink::kSocket); /* in /var/run, where only root writes */
    if (s < 0 || bind(s, reinterpret_cast<const sockaddr *>(&at), sizeof(at)) ||
        chmod(dragonlink::kSocket, 0666) || listen(s, 4)) {
        perror("dragonlinkd: socket");
        return 71;
    }
    for (;;) {
        const int fd = accept(s, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            perror("dragonlinkd: accept");
            return 71;
        }
        serve(fd);
        close(fd);
    }
}
