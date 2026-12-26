#define _GNU_SOURCE
#include "dialog.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_ANSWER (1024 * 1024)   // las rutas de una selección muy grande

extern char** environ;

// "*.png *.jpg", para el filtro.
static void patterns(const DialogOptions* o, char* out, size_t size) {
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < o->type_count && used < size; i++)
        used += (size_t)snprintf(out + used, size - used, "%s*%s", i ? " " : "", o->types[i]);
}

static bool run(Dialog* d, char* const argv[]) {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return false;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    int problem = posix_spawnp(&d->pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    if (problem) {
        close(ends[0]);
        d->pid = 0;
        return false;
    }
    fcntl(ends[0], F_SETFL, O_NONBLOCK);
    d->fd = ends[0];
    return true;
}

bool dialog_open(Dialog* d, const DialogOptions* o) {
    *d = (Dialog){ .fd = -1 };
    char filter[DIALOG_MAX_TYPES * 20], title[512], option[DIALOG_MAX_TYPES * 20 + 32], name[4200];
    patterns(o, filter, sizeof filter);

    snprintf(title, sizeof title, "--title=%s", o->title);
    char* argv[12];
    int n = 0;
    argv[n++] = "zenity";
    argv[n++] = "--file-selection";
    argv[n++] = title;
    if (o->save_as) {
        snprintf(name, sizeof name, "--filename=%s", o->save_as);
        argv[n++] = "--save";
        argv[n++] = name;
    }
    if (o->many) {
        argv[n++] = "--multiple";
        argv[n++] = "--separator=\n";
    }
    if (filter[0]) {
        snprintf(option, sizeof option, "--file-filter=%s", filter);
        argv[n++] = option;
    }
    argv[n] = NULL;
    if (run(d, argv)) return true;

    n = 0;
    argv[n++] = "kdialog";
    argv[n++] = "--title";
    argv[n++] = (char*)o->title;
    if (o->many) {
        argv[n++] = "--multiple";
        argv[n++] = "--separate-output";
    }
    argv[n++] = o->save_as ? "--getsavefilename" : "--getopenfilename";
    argv[n++] = o->save_as ? (char*)o->save_as : ".";
    if (filter[0]) argv[n++] = filter;
    argv[n] = NULL;
    return run(d, argv);
}

bool dialog_read(Dialog* d) {
    while (d->fd >= 0) {
        char part[4096];
        ssize_t n = read(d->fd, part, sizeof part);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return false;
        char* longer = n > 0 && d->length + (size_t)n < MAX_ANSWER ? realloc(d->text, d->length + (size_t)n + 1) : NULL;
        if (!longer) {
            d->failed = n != 0;
            close(d->fd);
            d->fd = -1;
            break;
        }
        d->text = longer;
        memcpy(d->text + d->length, part, (size_t)n);
        d->length += (size_t)n;
        d->text[d->length] = '\0';
    }
    return true;
}

void dialog_close(Dialog* d) {
    if (d->fd >= 0) close(d->fd);
    if (d->pid > 0) {
        kill(d->pid, SIGKILL);   // ya sin efecto si terminó: sigue sin recoger
        while (waitpid(d->pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    free(d->text);
    *d = (Dialog){ .fd = -1 };
}
