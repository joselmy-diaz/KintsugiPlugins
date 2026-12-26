#define _GNU_SOURCE
#include "launch.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

static void close_fd(int* fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

// Tubería con las dos puntas por encima de 2: así dup2 en el hijo no pisa ninguna.
static bool make_pipe(int ends[2]) {
    if (pipe2(ends, O_CLOEXEC) != 0) {
        ends[0] = ends[1] = -1;
        return false;
    }
    for (int i = 0; i < 2; i++) {
        if (ends[i] > 2) continue;
        int high = fcntl(ends[i], F_DUPFD_CLOEXEC, 3);
        int problem = errno;
        close(ends[i]);
        ends[i] = high;
        if (high >= 0) continue;
        close_fd(&ends[0]);
        close_fd(&ends[1]);
        errno = problem;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// El guardián. Por su tubería llegan enteros: +grupo al nacer, -grupo al acabar.
// ---------------------------------------------------------------------------

#define MAX_GROUPS 4096

static pid_t guard;
static int   guard_pipe = -1;

// Es un fork de un programa con hilos: solo llamadas al sistema.
static _Noreturn void guard_run(int from) {
    static int groups[MAX_GROUPS];
    int count = 0, said[64];
    prctl(PR_SET_NAME, "kintsugi-guard");
    setsid();   // Ctrl+C y Ctrl+Z son del programa
    if (chdir("/") != 0) _exit(1);
    // Nada abierto: si se quedara con la salida del script, quien la lee no vería su final.
    if (dup2(from, 0) != 0 || syscall(SYS_close_range, 1U, ~0U, 0U) != 0) _exit(1);
    for (;;) {
        ssize_t n = read(0, said, sizeof said);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        for (size_t i = 0; i < (size_t)n / sizeof *said; i++) {
            if (said[i] > 0 && count < MAX_GROUPS) groups[count++] = said[i];
            for (int k = 0; said[i] < 0 && k < count; k++)
                if (groups[k] == -said[i]) groups[k--] = groups[--count];
        }
    }
    for (int k = 0; k < count; k++) kill(-groups[k], SIGKILL);
    _exit(0);
}

static void guard_tell(int group) {
    ssize_t n = guard_pipe >= 0 ? write(guard_pipe, &group, sizeof group) : 0;
    (void)n;   // si alguien mató al guardián, queda PR_SET_PDEATHSIG
}

static void guard_start(void) {
    if (guard) return;
    int ends[2];
    if (!make_pipe(ends)) return;
    pid_t pid = fork();
    if (pid == 0) guard_run(ends[0]);
    close(ends[0]);
    if (pid < 0) {
        close(ends[1]);
        return;
    }
    guard = pid;
    guard_pipe = ends[1];
}

void launch_end(void) {
    if (!guard) return;
    close_fd(&guard_pipe);
    while (waitpid(guard, NULL, 0) < 0 && errno == EINTR) {}
    guard = 0;
}

// ---------------------------------------------------------------------------
// El hijo
// ---------------------------------------------------------------------------

typedef struct { int problem; bool folder; } Report;   // por qué no arrancó

// Entre fork y exec: solo llamadas al sistema, sin pedir memoria.
static _Noreturn void child_run(const Launch* what, char* const* programs, const int fds[3], int report, pid_t parent) {
    Report r = { 0 };
    struct sigaction normal = { .sa_handler = SIG_DFL };
    for (int s = 1; s < NSIG; s++) sigaction(s, &normal, NULL);
    if (what->detach) {
        setsid();
    } else {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(127);   // murió antes del prctl
        guard_tell(getpid());                  // aquí y no en el padre: no hay un momento sin apuntar
    }
    for (int i = 0; i < 3; i++) {
        if (fds[i] >= 0 && dup2(fds[i], i) < 0) r.problem = errno;
    }
    if (!r.problem && what->cwd && chdir(what->cwd) != 0) r = (Report){ errno, true };
    if (!r.problem) {
        // Tampoco lo que otra biblioteca abriera sin O_CLOEXEC.
        syscall(SYS_close_range, 3U, ~0U, CLOSE_RANGE_CLOEXEC);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        r.problem = ENOENT;
        for (; *programs; programs++) {
            execve(*programs, what->argv, what->env);
            if (errno == ENOENT || errno == ENOTDIR) continue;
            r.problem = errno;
            if (errno != EACCES) break;   // sin permiso: puede haber otro más adelante en PATH
        }
    }
    ssize_t n = write(report, &r, sizeof r);
    (void)n;
    _exit(127);
}

// Dónde puede estar: su ruta, o cada carpeta del PATH que va a recibir.
static char** candidates(const Launch* what) {
    const char* name = what->argv[0];
    const char* path = "/usr/local/bin:/usr/bin:/bin";
    for (char** e = what->env; *e; e++) if (strncmp(*e, "PATH=", 5) == 0) path = *e + 5;
    size_t count = 2;
    for (const char* c = path; *c; c++) count += *c == ':';
    char** list = calloc(count, sizeof *list);
    if (!list) return NULL;
    if (strchr(name, '/')) {
        list[0] = strdup(name);
        return list;
    }
    size_t n = 0;
    while (*path) {
        int length = (int)strcspn(path, ":");
        // Una parte vacía sería la carpeta en la que se esté: no.
        if (length && asprintf(&list[n], "%.*s/%s", length, path, name) < 0) list[n] = NULL;
        if (length && list[n]) n++;
        path += length + (path[length] == ':');
    }
    return list;
}

static void free_list(char** list) {
    for (char** t = list; t && *t; t++) free(*t);
    free(list);
}

void launch_free(Launch* what) {
    free_list(what->argv);
    free_list(what->env);
    free(what->cwd);
    *what = (Launch){ 0 };
}

bool launch(const Launch* what, Launched* child, char* error, size_t size) {
    *child = (Launched){ .detached = what->detach, .pidfd = -1, .in = -1, .out = -1, .err = -1 };
    int in[2] = { -1, -1 }, out[2] = { -1, -1 }, err[2] = { -1, -1 }, report[2] = { -1, -1 };
    Report r = { 0 };
    char** programs = candidates(what);
    bool ready = programs != NULL;
    if (what->no_input || what->detach) {
        int null = open("/dev/null", (what->detach ? O_RDWR : O_RDONLY) | O_CLOEXEC);
        in[0] = null >= 0 ? fcntl(null, F_DUPFD_CLOEXEC, 3) : -1;
        close_fd(&null);
        ready = ready && in[0] >= 0;
    } else {
        ready = ready && make_pipe(in);
    }
    if (!what->detach) ready = ready && make_pipe(out) && (what->errors != ERRORS_PIPE || make_pipe(err));
    ready = ready && make_pipe(report);
    if (!ready) {
        r.problem = errno;
    } else {
        if (!what->detach) guard_start();
        pid_t parent = getpid(), pid = fork();
        if (pid == 0) {
            int fds[3] = { in[0], out[1], what->errors == ERRORS_OUTPUT ? out[1] : err[1] };
            if (what->detach) fds[1] = fds[2] = in[0];
            child_run(what, programs, fds, report[1], parent);
        }
        if (pid < 0) r.problem = errno;
        else child->pid = pid;
    }
    close_fd(&in[0]);
    close_fd(&out[1]);
    close_fd(&err[1]);
    close_fd(&report[1]);
    if (child->pid) {
        // Se cierra sola con exec; si no, dice por qué.
        ssize_t n;
        while ((n = read(report[0], &r, sizeof r)) < 0 && errno == EINTR) {}
        if (n != (ssize_t)sizeof r) r = (Report){ 0 };
        if (!r.problem) {
            child->pidfd = (int)syscall(SYS_pidfd_open, child->pid, 0);   // siempre con O_CLOEXEC
            if (child->pidfd < 0) {
                r.problem = errno;
                launch_kill(child);
            }
        }
        if (r.problem) launch_reap(child);   // y pid queda a 0
    }
    close_fd(&report[0]);
    free_list(programs);
    if (r.problem) {
        close_fd(&in[1]);
        close_fd(&out[0]);
        close_fd(&err[0]);
        snprintf(error, size, "%s: %s", r.folder ? what->cwd : what->argv[0], strerror(r.problem));
        return false;
    }
    child->in = in[1];
    child->out = out[0];
    child->err = err[0];
    int ours[] = { child->in, child->out, child->err };
    for (int i = 0; i < 3; i++) if (ours[i] >= 0) fcntl(ours[i], F_SETFL, O_NONBLOCK);
    return true;
}

void launch_kill(const Launched* child) {
    if (child->pid > 0) kill(-child->pid, SIGKILL);
}

int launch_reap(Launched* child) {
    // Primero sin recogerlo: mientras es un zombi, el número de su grupo es suyo.
    siginfo_t info;
    while (waitid(P_PID, (id_t)child->pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
    if (!child->detached) {
        launch_kill(child);
        guard_tell(-child->pid);
    }
    int status = -1;
    pid_t got;
    while ((got = waitpid(child->pid, &status, 0)) < 0 && errno == EINTR) {}
    close_fd(&child->pidfd);
    child->pid = 0;
    return got > 0 ? status : -1;
}
