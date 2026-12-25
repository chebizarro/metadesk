#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _DARWIN_C_SOURCE
#include "pty_launcher_posix.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#include <sys/event.h>
#include <util.h>
#else
#include <pty.h>
#include <sys/syscall.h>
#endif
#ifdef HAVE_PTY_SYSTEMD
#include <systemd/sd-bus.h>
#endif

enum { CONTROL = 3 };
enum { STARTED = 1, EXITED, CLEANED, FAILED, GROUP_ONLY };
typedef struct { int type, status; } Reply;

static void reply(int type, int status)
{
    Reply r = {type, status};
    const char *p = (const char *)&r;
    size_t left = sizeof(r);
    while (left) {
        ssize_t n = send(CONTROL, p, left, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n;
        left -= (size_t)n;
    }
}

#ifdef HAVE_PTY_SYSTEMD
typedef struct {
    sd_bus *bus;
    char unit[96];
} Scope;

typedef struct { const char *unit; bool done, ok; } Job;

static int job_removed(sd_bus_message *m, void *data, sd_bus_error *error)
{
    (void)error;
    Job *j = data;
    uint32_t id;
    const char *path, *unit, *result;
    if (sd_bus_message_read(m, "uoss", &id, &path, &unit, &result) > 0 &&
        !strcmp(j->unit, unit)) {
        j->done = true;
        j->ok = !strcmp(result, "done");
    }
    return 0;
}

static bool scope_job(Scope *s, pid_t pid)
{
    const char *dest = "org.freedesktop.systemd1", *path = "/org/freedesktop/systemd1";
    const char *iface = "org.freedesktop.systemd1.Manager";
    sd_bus_message *m = NULL;
    sd_bus_slot *match = NULL;
    Job job = {.unit = s->unit};
    int rc = sd_bus_match_signal(s->bus, &match, dest, path, iface, "JobRemoved",
                                 job_removed, &job);
    if (rc >= 0) rc = sd_bus_message_new_method_call(s->bus, &m, dest, path, iface,
                                                    pid ? "StartTransientUnit" : "StopUnit");
    if (rc >= 0) rc = sd_bus_message_append(m, "ss", s->unit, "fail");
    if (pid && rc >= 0)
        rc = sd_bus_message_append(m, "a(sv)a(sa(sv))", 2,
             "PIDs", "au", 1, (uint32_t)pid, "TimeoutStopUSec", "t", (uint64_t)500000, 0);
    sd_bus_error error = SD_BUS_ERROR_NULL;
    if (rc >= 0) rc = sd_bus_call(s->bus, m, 750000, &error, NULL);
    bool empty = !pid && sd_bus_error_has_name(&error, "org.freedesktop.systemd1.NoSuchUnit");
    sd_bus_error_free(&error);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (rc >= 0 && !job.done) {
        rc = sd_bus_process(s->bus, NULL);
        if (rc != 0) continue;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left = 1000000 - (now.tv_sec - start.tv_sec) * INT64_C(1000000) -
                       (now.tv_nsec - start.tv_nsec) / 1000;
        if (left <= 0) break;
        rc = sd_bus_wait(s->bus, (uint64_t)left);
    }
    sd_bus_message_unref(m);
    sd_bus_slot_unref(match);
    return job.ok || empty;
}

static bool scope_start(Scope *s, pid_t pid)
{
    snprintf(s->unit, sizeof(s->unit), "metadesk-pty-%ld-%ld.scope", (long)getpid(), (long)pid);
    if (sd_bus_open_user(&s->bus) < 0) return false;
    sd_bus_set_method_call_timeout(s->bus, 750000);
    if (sd_bus_call_method(s->bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
          "org.freedesktop.systemd1.Manager", "Subscribe", NULL, NULL, "") < 0)
        return false;
    return scope_job(s, pid);
}
#endif

static void signal_session(pid_t pid, int sig)
{
#ifdef __APPLE__
    /* Job-control shells can put ordinary jobs in additional process groups. */
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytes > 0 && bytes < INT_MAX / 2) {
        pid_t *pids = malloc((size_t)bytes * 2);
        if (pids) {
            int n = proc_listpids(PROC_ALL_PIDS, 0, pids, bytes * 2);
            for (int i = 0; i < n / (int)sizeof(*pids); ++i)
                if (pids[i] > 0 && pids[i] != pid && getsid(pids[i]) == pid)
                    (void)kill(pids[i], sig);
            free(pids);
        }
    }
#endif
    (void)kill(-pid, sig);
}

static int watch_exit(pid_t pid)
{
#ifdef __APPLE__
    int fd = kqueue();
    if (fd < 0) return -1;
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(fd, &ev, 1, NULL, 0, NULL) == 0) return fd;
    close(fd);
    return -1;
#else
    return (int)syscall(SYS_pidfd_open, pid, 0);
#endif
}

int host_pty_posix_helper(int argc, char **argv)
{
    /* argv: trusted passwd shell, login argv[0], and local working directory.
     * fd 0 is the PTY slave; fd 3 is the lifetime/control socket. */
    if (argc != 3 || !getuid() || getuid() != geteuid() || getgid() != getegid() ||
        !isatty(0) || fcntl(CONTROL, F_SETFD, FD_CLOEXEC) < 0 || setsid() < 0) return 1;
    signal(SIGPIPE, SIG_IGN);
    int gate[2], exec_status[2];
    if (pipe(gate) || pipe(exec_status) || fcntl(exec_status[1], F_SETFD, FD_CLOEXEC) < 0)
        return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        close(CONTROL);
        close(gate[1]);
        close(exec_status[0]);
        char start;
        if (read(gate[0], &start, 1) != 1) _exit(126);
        close(gate[0]);
        if (setsid() < 0 || ioctl(0, TIOCSCTTY, 0) < 0 || dup2(0, 1) < 0 ||
            dup2(0, 2) < 0 || chdir(argv[2]) < 0) goto child_error;
        signal(SIGPIPE, SIG_DFL);
        execl(argv[0], argv[1], (char *)NULL);
child_error:
        start = 0;
        ssize_t ignored = write(exec_status[1], &start, 1);
        (void)ignored;
        _exit(126);
    }
    close(gate[0]);
    close(exec_status[1]);
    close(0);
    close(1);
    close(2);
    int watcher = watch_exit(pid);
    bool clean = true, started = false, exited = false, graceful = false;
    siginfo_t status = {0};
#ifdef HAVE_PTY_SYSTEMD
    Scope scope = {0};
    bool scoped = watcher >= 0 && scope_start(&scope, pid);
    if (!scoped) reply(GROUP_ONLY, 0);
#else
    reply(GROUP_ONLY, 0);
#endif
    if (watcher >= 0 && write(gate[1], "s", 1) == 1) {
        char failed;
        ssize_t n;
        do n = read(exec_status[0], &failed, 1); while (n < 0 && errno == EINTR);
        started = n == 0;
    }
    close(gate[1]);
    close(exec_status[0]);
    if (started) reply(STARTED, 0);
    while (started) {
        struct pollfd fds[] = {{CONTROL, POLLIN, 0}, {exited ? -1 : watcher, POLLIN, 0}};
        int n = poll(fds, 2, graceful ? 2000 : -1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (fds[1].revents && !waitid(P_PID, (id_t)pid, &status, WEXITED | WNOWAIT | WNOHANG) &&
            status.si_pid) {
            exited = true;
            reply(EXITED, status.si_code == CLD_EXITED ? status.si_status : -status.si_status);
        }
        if (fds[0].revents) {
            char cmd;
            if (recv(CONTROL, &cmd, 1, 0) != 1 || cmd != 'h') break;
            if (!graceful) signal_session(pid, SIGHUP);
            graceful = true;
        }
        if (exited && graceful) break;
    }
    signal_session(pid, SIGKILL);
    (void)kill(pid, SIGKILL);
#ifdef HAVE_PTY_SYSTEMD
    if (scoped) {
        /* Stop completes only after the scope stops. Keep the leader PID
         * reserved until all group-directed signals have been sent. */
        clean = scope_job(&scope, 0);
    }
    sd_bus_unref(scope.bus);
#endif
    int code = 0;
    pid_t waited;
    do waited = waitpid(pid, &code, 0); while (waited < 0 && errno == EINTR);
    if (started && !exited && waited == pid)
        reply(EXITED, WIFEXITED(code) ? WEXITSTATUS(code) : -WTERMSIG(code));
    reply(started && clean && waited == pid ? CLEANED : FAILED, 0);
    return clean ? 0 : 1;
}

typedef struct Launch Launch;
enum { ENV_MAX = 48 };
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t drained;
    Launch *head;
    char executable[4096], shell[4096], cwd[4096], login[4097];
    /* The complete child environment: fixed identity/terminal entries, then
     * the trusted HostPtyLaunch.env entries (borrowed for the service lifetime). */
    char home[4096 + 5], user[256 + 5], logname[256 + 8], shell_var[4096 + 6], runtime[64];
    char *env[ENV_MAX + 1];
} Launcher;

struct Launch {
    Launcher *owner;
    HostPty *pty;
    Launch *next;
    uint64_t gen;
    struct winsize size;
    int master, wake[2];
    bool read_arm, write_arm, released, discard;
    unsigned stop;
};

static void notify(Launch *s, HostPtyEvent e, int status)
{
    host_pty_notify(s->pty, s->gen, e, (HostPtyChild){.process = (uintptr_t)s},
                    status < 0 ? 0 : status, status < 0 ? -status : 0);
}

static int private_fd(int fd)
{
    int result = fcntl(fd, F_DUPFD_CLOEXEC, CONTROL + 1);
    close(fd);
    return result;
}

static bool nonblock(int fd)
{
    return fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

static int open_helper(Launch *s, pid_t *pid)
{
    int master, slave, sockets[2];
    if (openpty(&master, &slave, NULL, NULL, &s->size)) return -1;
    s->master = private_fd(master);
    slave = private_fd(slave);
    int parent = -1, child = -1;
    if (s->master < 0 || slave < 0 || !nonblock(s->master) ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) goto done;
    parent = private_fd(sockets[0]);
    child = private_fd(sockets[1]);
#ifdef __APPLE__
    int one = 1;
    if (parent < 0 || setsockopt(parent, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) goto done;
#endif
    if (child < 0 || parent < 0) goto done;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) goto done;
    if (posix_spawnattr_init(&attr)) {
        posix_spawn_file_actions_destroy(&actions);
        goto done;
    }
    sigset_t empty, defaults;
    sigemptyset(&empty);
    sigfillset(&defaults);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef __APPLE__
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    int rc = posix_spawnattr_setflags(&attr, flags) ||
             posix_spawnattr_setsigmask(&attr, &empty) ||
             posix_spawnattr_setsigdefault(&attr, &defaults) ||
             posix_spawn_file_actions_adddup2(&actions, slave, 0) ||
             posix_spawn_file_actions_adddup2(&actions, slave, 1) ||
             posix_spawn_file_actions_adddup2(&actions, slave, 2) ||
             posix_spawn_file_actions_adddup2(&actions, child, CONTROL);
#ifndef __APPLE__
    if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, CONTROL + 1);
#endif
    Launcher *l = s->owner;
    /* The supervisor and shell see only l->env, never the host's environment. */
    char *args[] = {l->executable, "--internal-pty-supervisor", l->shell, l->login, l->cwd, NULL};
    if (!rc) rc = posix_spawn(pid, l->executable, &actions, &attr, args, l->env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (!rc) {
        close(child);
        close(slave);
        return parent;
    }
done:
    if (child >= 0) close(child);
    if (parent >= 0) close(parent);
    if (slave >= 0) close(slave);
    return -1;
}

static void kick(Launch *s)
{
    /* A full pipe already represents a wake. */
    ssize_t n;
    do n = write(s->wake[1], "w", 1); while (n < 0 && errno == EINTR);
}

static void *run_launch(void *data)
{
    Launch *s = data;
    Launcher *l = s->owner;
    pid_t helper = -1;
    int control = open_helper(s, &helper);
    bool started = false, finished = false, master_closed = false;
    unsigned sent = 0;
    if (control < 0) {
        notify(s, HOST_PTY_SPAWN_FAILED, 0);
        finished = true;
    }
    for (;;) {
        pthread_mutex_lock(&l->mu);
        bool released = s->released, discard = s->discard;
        unsigned stop = s->stop;
        short events = (s->read_arm ? POLLIN : 0) | (s->write_arm ? POLLOUT : 0);
        pthread_mutex_unlock(&l->mu);
        if (released || (finished && !started)) break;
        /* A non-draining cancellation must close the master: on Darwin a
         * full terminal can otherwise hold the dying session in tty teardown. */
        if (discard && !master_closed && s->master >= 0) {
            close(s->master);
            master_closed = true;
        }
        if (control >= 0 && stop > sent) {
            (void)send(control, stop == 2 ? "k" : "h", 1,
#ifdef __APPLE__
                       MSG_DONTWAIT
#else
                       MSG_DONTWAIT | MSG_NOSIGNAL
#endif
            );
            sent = stop;
        }
        struct pollfd fds[] = {{s->wake[0], POLLIN, 0}, {control, POLLIN, 0},
            {started && events && !master_closed ? s->master : -1, events, 0}};
        int n = poll(fds, 3, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents) {
            char buf[32];
            ssize_t ignored = read(s->wake[0], buf, sizeof(buf));
            (void)ignored;
        }
        if (fds[1].revents) {
            Reply r;
            ssize_t got = recv(control, &r, sizeof(r), MSG_WAITALL);
            if (got == sizeof(r) && r.type == GROUP_ONLY) {
                notify(s, HOST_PTY_GROUP_ONLY, 0);
#ifndef __APPLE__
                fprintf(stderr, "host[pty]: user scope unavailable; process-group cleanup only\n");
#endif
            } else if (got == sizeof(r) && r.type == STARTED) {
                started = true;
                notify(s, HOST_PTY_SPAWNED, 0);
            } else if (got == sizeof(r) && r.type == EXITED) {
                notify(s, HOST_PTY_EXITED, r.status);
            } else {
                finished = true;
                close(control);
                control = -1;
                notify(s, !started ? HOST_PTY_SPAWN_FAILED :
                    got == sizeof(r) && r.type == CLEANED ? HOST_PTY_CLEANED : HOST_PTY_CLEANUP_FAILED, 0);
            }
        }
        if (fds[2].revents) {
            pthread_mutex_lock(&l->mu);
            bool rd = s->read_arm && (fds[2].revents & (POLLIN | POLLHUP | POLLERR));
            bool wr = s->write_arm && (fds[2].revents & (POLLOUT | POLLHUP | POLLERR));
            if (rd) s->read_arm = false;
            if (wr) s->write_arm = false;
            pthread_mutex_unlock(&l->mu);
            if (rd) notify(s, HOST_PTY_READABLE, 0);
            if (wr) notify(s, HOST_PTY_WRITABLE, 0);
        }
    }
    if (control >= 0) close(control);
    if (!master_closed && s->master >= 0) close(s->master);
    /* A released endpoint may still have a live supervisor cleaning up. */
    if (helper > 0) while (waitpid(helper, NULL, 0) < 0 && errno == EINTR) {}
    pthread_mutex_lock(&l->mu);
    Launch **at = &l->head;
    while (*at != s) at = &(*at)->next;
    *at = s->next;
    close(s->wake[0]);
    close(s->wake[1]);
    free(s);
    pthread_cond_signal(&l->drained);
    pthread_mutex_unlock(&l->mu);
    return NULL;
}

static bool submit(void *data, HostPty *pty, uint64_t gen, unsigned cols, unsigned rows)
{
    Launcher *l = data;
    Launch *s = calloc(1, sizeof(*s));
    if (!s) return false;
    s->owner = l;
    s->pty = pty;
    s->gen = gen;
    s->master = -1;
    s->size = (struct winsize){.ws_col = cols, .ws_row = rows};
    int fds[2];
    if (pipe(fds)) { free(s); return false; }
    s->wake[0] = private_fd(fds[0]);
    s->wake[1] = private_fd(fds[1]);
    pthread_attr_t attr;
    if (s->wake[0] >= 0 && s->wake[1] >= 0 && nonblock(s->wake[0]) &&
        nonblock(s->wake[1]) && !pthread_attr_init(&attr)) {
        pthread_t thread;
        pthread_mutex_lock(&l->mu);
        int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!rc) rc = pthread_create(&thread, &attr, run_launch, s);
        if (!rc) { s->next = l->head; l->head = s; }
        pthread_mutex_unlock(&l->mu);
        pthread_attr_destroy(&attr);
        if (!rc) return true;
    }
    for (int i = 0; i < 2; ++i) if (s->wake[i] >= 0) close(s->wake[i]);
    free(s);
    return false;
}

static int transfer(HostPtyChild child, uint8_t *out, const uint8_t *in, size_t len)
{
    Launch *s = (Launch *)child.process;
    ssize_t n;
    do n = out ? read(s->master, out, len) : write(s->master, in, len); while (n < 0 && errno == EINTR);
    if (n >= 0) return (int)n;
    if (out && errno == EIO) return 0;
    if (errno != EAGAIN && errno != EWOULDBLOCK) return HOST_PTY_ERROR;
    pthread_mutex_lock(&s->owner->mu);
    if (out) s->read_arm = true;
    else s->write_arm = true;
    kick(s);
    pthread_mutex_unlock(&s->owner->mu);
    return HOST_PTY_AGAIN;
}

static int read_master(void *d, HostPtyChild c, uint8_t *b, size_t n)
{ (void)d; return transfer(c, b, NULL, n); }

static int write_master(void *d, HostPtyChild c, const uint8_t *b, size_t n)
{ (void)d; return transfer(c, NULL, b, n); }

static bool resize_master(void *d, HostPtyChild c, unsigned cols, unsigned rows)
{
    (void)d;
    struct winsize size = {.ws_col = cols, .ws_row = rows};
    return ioctl(((Launch *)c.process)->master, TIOCSWINSZ, &size) == 0;
}

static int interrupt_byte(void *d, HostPtyChild c)
{
    (void)d;
    struct termios t;
    return tcgetattr(((Launch *)c.process)->master, &t) == 0 && t.c_cc[VINTR] != _POSIX_VDISABLE
        ? t.c_cc[VINTR] : -1;
}

static void terminate(void *data, uint64_t gen, bool force)
{
    Launcher *l = data;
    pthread_mutex_lock(&l->mu);
    for (Launch *s = l->head; s; s = s->next) if (s->gen == gen) {
        if (s->stop < (force ? 2u : 1u)) s->stop = force ? 2 : 1;
        kick(s);
        break;
    }
    pthread_mutex_unlock(&l->mu);
}

static void release(void *data, uint64_t gen, HostPtyChild c)
{
    (void)gen;
    Launcher *l = data;
    Launch *s = (Launch *)c.process;
    pthread_mutex_lock(&l->mu);
    s->released = true;
    kick(s);
    pthread_mutex_unlock(&l->mu);
}

static void discard_io(void *data, HostPtyChild c)
{
    Launcher *l = data;
    Launch *s = (Launch *)c.process;
    pthread_mutex_lock(&l->mu);
    s->discard = true;
    kick(s);
    pthread_mutex_unlock(&l->mu);
}

static void detach(void *data)
{
    Launcher *l = data;
    pthread_mutex_lock(&l->mu);
    for (Launch *s = l->head; s; s = s->next) { s->released = true; kick(s); }
    while (l->head) pthread_cond_wait(&l->drained, &l->mu);
    pthread_mutex_unlock(&l->mu);
    pthread_cond_destroy(&l->drained);
    pthread_mutex_destroy(&l->mu);
    free(l);
}

/* Adds or replaces one NAME=value entry. Names are portable shell names. */
static bool add_env(Launcher *l, size_t *count, char *entry)
{
    size_t name = strcspn(entry, "=");
    if (!name || !entry[name] || !(isalpha((unsigned char)entry[0]) || entry[0] == '_')) return false;
    for (size_t i = 0; i < name; ++i)
        if (!isalnum((unsigned char)entry[i]) && entry[i] != '_') return false;
    for (const unsigned char *p = (const unsigned char *)entry; *p; ++p)
        if (*p < ' ' || *p == 127) return false;
    for (size_t i = 0; i < *count; ++i)
        if (!strncmp(l->env[i], entry, name + 1)) { l->env[i] = entry; return true; }
    if (*count == ENV_MAX) return false;
    l->env[(*count)++] = entry;
    l->env[*count] = NULL;
    return true;
}

static bool compose_env(Launcher *l, const char *user, const char *home, const char *const *extra)
{
    size_t n = 0;
    static char term[] = "TERM=xterm-256color";
    static char path[] = "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
    snprintf(l->home, sizeof(l->home), "HOME=%s", home);
    snprintf(l->user, sizeof(l->user), "USER=%s", user);
    snprintf(l->logname, sizeof(l->logname), "LOGNAME=%s", user);
    snprintf(l->shell_var, sizeof(l->shell_var), "SHELL=%s", l->shell);
    if (!add_env(l, &n, l->home) || !add_env(l, &n, l->user) || !add_env(l, &n, l->logname) ||
        !add_env(l, &n, l->shell_var) || !add_env(l, &n, term) || !add_env(l, &n, path))
        return false;
#ifndef __APPLE__
    snprintf(l->runtime, sizeof(l->runtime), "XDG_RUNTIME_DIR=/run/user/%lu", (unsigned long)getuid());
    if (!add_env(l, &n, l->runtime)) return false;
#endif
    for (; extra && *extra; ++extra)
        if (!add_env(l, &n, (char *)*extra)) return false;
    return true;
}

/* Policy overrides are used verbatim: no PATH search, no relative paths. */
static bool executable_file(const char *path)
{
    struct stat st;
    return path[0] == '/' && !stat(path, &st) && S_ISREG(st.st_mode) && !access(path, X_OK);
}

static bool directory(const char *path)
{
    struct stat st;
    return path[0] == '/' && !stat(path, &st) && S_ISDIR(st.st_mode) && !access(path, X_OK);
}

bool host_pty_posix_register(HostPty *pty)
{
    if (!pty || !getuid() || getuid() != geteuid() || getgid() != getegid()) return false;
    Launcher *l = calloc(1, sizeof(*l));
    if (!l) return false;
    const char *why = NULL;
    int error = 0;
    HostPtyLaunch launch = host_pty_launch(pty);
    struct passwd pwd, *found = NULL;
    char buf[16384];
    if (launch.shell && !executable_file(launch.shell)) {
        why = "policy shell_executable is not an executable file";
        goto fail;
    }
    if (launch.cwd && !directory(launch.cwd)) {
        why = "policy shell_cwd is not a searchable directory";
        goto fail;
    }
    do error = getpwuid_r(getuid(), &pwd, buf, sizeof(buf), &found); while (error == EINTR);
    if (error || !found || pwd.pw_dir[0] != '/' || strlen(pwd.pw_dir) >= 4096 ||
        strlen(pwd.pw_name) >= 256) {
        why = "account lookup failed";
        goto fail;
    }
    const char *shell = launch.shell;
    if (!shell) {
        if (pwd.pw_shell[0] != '/' || access(pwd.pw_shell, X_OK)) {
            why = "login shell is not an absolute executable";
            error = pwd.pw_shell[0] == '/' ? errno : 0;
            goto fail;
        }
        shell = pwd.pw_shell;
    }
    const char *cwd = launch.cwd ? launch.cwd : pwd.pw_dir;
    if (snprintf(l->shell, sizeof(l->shell), "%s", shell) >= (int)sizeof(l->shell) ||
        snprintf(l->cwd, sizeof(l->cwd), "%s", cwd) >= (int)sizeof(l->cwd)) {
        why = "shell path too long";
        goto fail;
    }
    /* A login shell: argv[0] is the executable's base name prefixed with '-'. */
    snprintf(l->login, sizeof(l->login), "-%s", strrchr(l->shell, '/') + 1);
    if (!compose_env(l, pwd.pw_name, pwd.pw_dir, launch.env)) {
        why = "invalid shell environment entry";
        goto fail;
    }
#ifdef __APPLE__
    uint32_t size = sizeof(l->executable);
    bool located = !_NSGetExecutablePath(l->executable, &size);
#else
    ssize_t n = readlink("/proc/self/exe", l->executable, sizeof(l->executable) - 1);
    bool located = n > 0 && n < (ssize_t)sizeof(l->executable) - 1;
#endif
    if (!located || access(l->executable, X_OK)) {
        why = "cannot locate the host executable for the supervisor";
        error = located ? errno : 0;
        goto fail;
    }
    int watcher = watch_exit(getpid());
    if (watcher < 0) {
        why = "process exit watch unavailable";
        error = errno;
        goto fail;
    }
    close(watcher);
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL)) {
        why = "openpty failed";
        error = errno;
        goto fail;
    }
    close(master);
    close(slave);
    if (pthread_mutex_init(&l->mu, NULL)) goto fail;
    if (pthread_cond_init(&l->drained, NULL)) { pthread_mutex_destroy(&l->mu); goto fail; }
    const HostPtyLauncher ops = {submit, read_master, write_master, resize_master, interrupt_byte,
                                 terminate, release, detach, discard_io};
    if (host_pty_register(pty, &ops, l)) return true;
    detach(l);
    return false;
fail:
    if (why)
        fprintf(stderr, "host[pty]: %s%s%s; shell unavailable\n", why, error ? ": " : "",
                error ? strerror(error) : "");
    free(l);
    return false;
}
