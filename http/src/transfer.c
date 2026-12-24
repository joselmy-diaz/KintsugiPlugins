#define _GNU_SOURCE
#include "transfer.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "waiter.h"

bool bytes_add(Bytes* b, const char* data, size_t length) {
    if (length > SIZE_MAX / 2 - b->length) return false;
    size_t needed = b->length + length + 1;
    if (needed > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 1024;
        while (capacity < needed) capacity *= 2;
        char* bigger = realloc(b->data, capacity);
        if (!bigger) return false;
        b->data = bigger;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, data, length);
    b->length += length;
    b->data[b->length] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// El hilo
// ---------------------------------------------------------------------------

static pthread_once_t  once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Transfer*       incoming;    // con lock: las que aún no ha visto el hilo
static bool            stopping;    // con lock
static CURLM*          multi;       // NULL: no se pudo arrancar
static pthread_t       thread;

static void fail(Transfer* t, const char* text) {
    if (!t->error[0]) snprintf(t->error, sizeof t->error, "%s", text);
}

// http.download: el archivo aparece entero en su sitio, o no aparece.
static void finish_file(Transfer* t) {
    if (!t->file) return;
    bool written = fclose(t->file) == 0;
    t->file = NULL;
    if (!written) fail(t, "could not write the file");
    bool good = !t->error[0] && t->status >= 200 && t->status < 300;
    if (good && rename(t->partial, t->path) != 0) {
        fail(t, strerror(errno));
        good = false;
    }
    if (!good) unlink(t->partial);
}

static void finish(Transfer* t, CURLcode code) {
    if (code != CURLE_OK) fail(t, t->curl_error[0] ? t->curl_error : curl_easy_strerror(code));
    curl_easy_getinfo(t->easy, CURLINFO_RESPONSE_CODE, &t->status);
    curl_easy_getinfo(t->easy, CURLINFO_TOTAL_TIME, &t->seconds);
    const char* url = NULL;
    curl_easy_getinfo(t->easy, CURLINFO_EFFECTIVE_URL, &url);
    t->url = strdup(url ? url : "");
    curl_easy_cleanup(t->easy);
    t->easy = NULL;
    finish_file(t);
    atomic_store(&t->done, true);
    waiter_wake();
    transfer_release(t);
}

static void* run(void* unused) {
    (void)unused;
    Transfer* active = NULL;   // enlazadas por next
    for (;;) {
        pthread_mutex_lock(&lock);
        Transfer* fresh = incoming;
        incoming = NULL;
        bool stop = stopping;
        pthread_mutex_unlock(&lock);
        while (fresh) {
            Transfer* t = fresh;
            fresh = t->next;
            CURLMcode added = curl_multi_add_handle(multi, t->easy);
            if (added != CURLM_OK) {
                fail(t, curl_multi_strerror(added));
                finish(t, CURLE_OK);
                continue;
            }
            t->next = active;
            active = t;
        }
        int running = 0;
        if (!stop) curl_multi_perform(multi, &running);

        CURLMsg* message;
        int left;
        while (!stop && (message = curl_multi_info_read(multi, &left))) {
            if (message->msg != CURLMSG_DONE) continue;
            CURLcode code = message->data.result;   // antes de quitarlo: después el mensaje no vale
            CURL* easy = message->easy_handle;
            for (Transfer** at = &active; *at; at = &(*at)->next) {
                if ((*at)->easy != easy) continue;
                Transfer* t = *at;
                *at = t->next;
                curl_multi_remove_handle(multi, easy);
                finish(t, code);
                break;
            }
        }
        for (Transfer** at = &active; *at;) {
            Transfer* t = *at;
            if (!stop && !atomic_load(&t->cancelled)) {
                at = &t->next;
                continue;
            }
            *at = t->next;
            curl_multi_remove_handle(multi, t->easy);
            fail(t, "cancelled");
            finish(t, CURLE_OK);
        }
        if (stop) return NULL;
        curl_multi_poll(multi, NULL, 0, 60000, NULL);   // o hasta curl_multi_wakeup
    }
}

static void stop_thread(void) {
    pthread_mutex_lock(&lock);
    stopping = true;
    pthread_mutex_unlock(&lock);
    curl_multi_wakeup(multi);
    pthread_join(thread, NULL);
}

static void start_thread(void) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return;
    CURLM* created = curl_multi_init();
    if (!created) return;
    multi = created;
    // Sin señales en este hilo: son del programa (y escribir en una conexión
    // cerrada no debe terminarlo).
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    bool started = pthread_create(&thread, NULL, run, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (!started) {
        curl_multi_cleanup(multi);
        multi = NULL;
        return;
    }
    // Después de curl_global_init: así se para antes de que OpenSSL se limpie.
    atexit(stop_thread);
}

// ---------------------------------------------------------------------------
// Lo que llega
// ---------------------------------------------------------------------------

static size_t on_body(char* data, size_t size, size_t count, void* user) {
    Transfer* t = user;
    size_t length = size * count;
    if (t->file) {
        // Lo que no es un 2xx (la página de un error) no va al archivo.
        long status = 0;
        curl_easy_getinfo(t->easy, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300) return length;
        if (fwrite(data, 1, length, t->file) == length) return length;
        snprintf(t->error, sizeof t->error, "could not write the file: %s", strerror(errno));
        return CURL_WRITEFUNC_ERROR;
    }
    if (length > t->max_size - t->response.length) {
        snprintf(t->error, sizeof t->error, "the response is larger than max_size (%zu bytes)", t->max_size);
        return CURL_WRITEFUNC_ERROR;
    }
    if (bytes_add(&t->response, data, length)) return length;
    fail(t, "out of memory");
    return CURL_WRITEFUNC_ERROR;
}

static size_t on_header(char* data, size_t size, size_t count, void* user) {
    Transfer* t = user;
    size_t length = size * count;
    if (length >= 5 && strncasecmp(data, "HTTP/", 5) == 0) {   // otra respuesta (redirección, 100)
        t->headers.length = 0;
        return length;
    }
    if (t->headers.length + length > 1024 * 1024) {
        fail(t, "the headers are too large");
        return CURL_WRITEFUNC_ERROR;
    }
    return bytes_add(&t->headers, data, length) ? length : CURL_WRITEFUNC_ERROR;
}

// ---------------------------------------------------------------------------

Transfer* transfer_new(void) {
    pthread_once(&once, start_thread);
    if (!multi) return NULL;
    Transfer* t = calloc(1, sizeof *t);
    if (!t) return NULL;
    atomic_init(&t->owners, 1);
    t->easy = curl_easy_init();
    if (!t->easy) {
        free(t);
        return NULL;
    }
    CURL* easy = t->easy;
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, t->curl_error);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, t);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, t);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "kintsugi-http/1.0");
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");   // lo que entienda curl (gzip...)
    // Ni file:// ni otros: una URL de fuera no debe leer archivos de aquí.
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
    return t;
}

bool transfer_start(Transfer* t) {
    if (t->path[0]) {
        static atomic_uint counter;
        snprintf(t->partial, sizeof t->partial, "%s.%ld-%u.part", t->path, (long)getpid(), atomic_fetch_add(&counter, 1));
        int fd = open(t->partial, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        t->file = fd >= 0 ? fdopen(fd, "wb") : NULL;
        if (!t->file) {
            snprintf(t->error, sizeof t->error, "could not create the file: %s", strerror(errno));
            if (fd >= 0) close(fd);
            return false;
        }
    }
    atomic_store(&t->owners, 2);
    pthread_mutex_lock(&lock);
    bool late = stopping;   // el programa está terminando
    if (!late) {
        t->next = incoming;
        incoming = t;
    }
    pthread_mutex_unlock(&lock);
    if (late) {
        atomic_store(&t->owners, 1);
        fail(t, "the program is ending");
        finish_file(t);
        return false;
    }
    curl_multi_wakeup(multi);
    return true;
}

void transfer_cancel(Transfer* t) {
    if (atomic_load(&t->done)) return;
    atomic_store(&t->cancelled, true);
    curl_multi_wakeup(multi);
}

void transfer_release(Transfer* t) {
    if (!t || atomic_fetch_sub(&t->owners, 1) != 1) return;
    if (t->easy) curl_easy_cleanup(t->easy);
    curl_slist_free_all(t->request_headers);
    free(t->body);
    free(t->response.data);
    free(t->headers.data);
    free(t->url);
    free(t);
}
