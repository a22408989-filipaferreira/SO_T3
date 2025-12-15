#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>

#include "scheduler.h"
#include "virtmem.h"
#include "msg.h"
#include "queue.h"

// ============================
// CONFIGURAÇÕES E SINCRONIZAÇÃO
// ============================

#define DEFAULT_CPUS 2

static volatile sig_atomic_t running = 1;

pthread_mutex_t mutex_ready;
pthread_mutex_t mutex_blocked;
pthread_mutex_t mutex_frame;

pthread_cond_t cond_ready;

// ============================
// CONTEXTO PARA THREADS
// ============================

typedef struct {
    queue_t *cq;
    queue_t *rq;
    queue_t *bq;
    int server_fd;

    uint32_t *now_ms;
    frame_table_t *frame_table;
    swap_hash_t *swap;

    int min_pages_threshold;
} Shared;

typedef struct {
    Shared *s;
    int cpu_id;
} CpuCtx;

// ============================
// SIGNAL HANDLER
// ============================

static void handle_signal(int sig) {
    (void)sig;
    running = 0;
}

// ============================
// ARGUMENTOS
// ============================

static int parse_args(int argc, char **argv, int *pages, int *frames, int *thr) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pages") == 0 && i + 1 < argc)
            *pages = atoi(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
            *frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc)
            *thr = atoi(argv[++i]);
        else if (strcmp(argv[i], "--algo") == 0 && i + 1 < argc) {
            if (set_eviction_algo(argv[++i]) < 0)
                fprintf(stderr, "Invalid --algo\n");
        }
    }
    return 0;
}

// ============================
// THREAD: COMMAND WORKER
// ============================

static void *command_thread(void *arg) {
    Shared *s = arg;
    printf("[Command] Worker running...\n");

    while (running) {
        uint32_t now = *s->now_ms;

        pthread_mutex_lock(&mutex_ready);
        pthread_mutex_lock(&mutex_blocked);

        check_new_commands(
            s->cq, s->bq, s->rq,
            s->server_fd, now,
            s->frame_table, s->swap
        );

        pthread_mutex_unlock(&mutex_blocked);
        pthread_mutex_unlock(&mutex_ready);

        pthread_cond_broadcast(&cond_ready);
        usleep(TICKS_MS * 1000);
    }

    printf("[Command] Worker stopped.\n");
    return NULL;
}

// ============================
// THREAD: BLOCKED WORKER
// ============================

static void *blocked_thread(void *arg) {
    Shared *s = arg;
    printf("[Blocked] Worker running...\n");

    while (running) {
        uint32_t now = *s->now_ms;

        pthread_mutex_lock(&mutex_blocked);
        check_blocked_queue(s->bq, s->cq, now);
        pthread_mutex_unlock(&mutex_blocked);

        usleep(TICKS_MS * 1000);
    }

    printf("[Blocked] Worker stopped.\n");
    return NULL;
}

// ============================
// THREAD: CPU WORKER
// ============================

static void *cpu_thread(void *arg) {
    CpuCtx *cpu = arg;
    Shared *s = cpu->s;

    pcb_t *running_task = NULL;
    printf("[CPU %d] Online.\n", cpu->cpu_id);

    while (running) {

        pthread_mutex_lock(&mutex_ready);

        while (s->rq->head == NULL && running) {
            pthread_cond_wait(&cond_ready, &mutex_ready);
        }

        if (!running) {
            pthread_mutex_unlock(&mutex_ready);
            break;
        }

        uint32_t now = *s->now_ms;
        int changed = scheduler(now, s->rq, s->cq, &running_task);

        pthread_mutex_unlock(&mutex_ready);

        if (changed > 0 && running_task != NULL) {

            pthread_mutex_lock(&mutex_frame);

            for (uint32_t i = 0; i < running_task->requested_pages.count; i++) {
                int vfn = running_task->requested_pages.ids[i];
                int dirty = 0;

                if (vfn < 0) {
                    dirty = 1;
                    vfn = -vfn;
                }

                page_eviction(
                    s->frame_table,
                    s->swap,
                    s->min_pages_threshold
                );

                pte_t *pte = page_request(
                    running_task,
                    s->frame_table,
                    s->swap,
                    vfn,
                    now
                );

                if (!pte) continue;

                pte->present = 1;
                pte->referenced = 1;
                pte->last_accessed = now;
                if (dirty) pte->dirty = 1;
            }

            pthread_mutex_unlock(&mutex_frame);
        }

        usleep(TICKS_MS * 1000 / 2);
    }

    printf("[CPU %d] Offline.\n", cpu->cpu_id);
    return NULL;
}

// ============================
// MAIN
// ============================

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);

    int pages = 20, frames = 30, threshold = 4;
    parse_args(argc, argv, &pages, &frames, &threshold);

    // Ctrl+C e Ctrl+Z terminam o simulador
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGTSTP, handle_signal);

    printf("OSSIM: pages=%d frames=%d cpus=%d algo=%s\n",
           pages, frames, DEFAULT_CPUS, get_eviction_algo_str());

    pthread_mutex_init(&mutex_ready, NULL);
    pthread_mutex_init(&mutex_blocked, NULL);
    pthread_mutex_init(&mutex_frame, NULL);
    pthread_cond_init(&cond_ready, NULL);

    queue_t cq = {0}, rq = {0}, bq = {0};

    frame_table_t *frame_table = create_frame_table(pages);
    swap_hash_t swap = {0};

    uint32_t time_ms = 0;

    int server_fd = setup_server_socket(SOCKET_PATH);
    if (server_fd < 0) {
        fprintf(stderr, "Failed to create socket\n");
        return 1;
    }

    Shared shared = {
        .cq = &cq,
        .rq = &rq,
        .bq = &bq,
        .server_fd = server_fd,
        .now_ms = &time_ms,
        .frame_table = frame_table,
        .swap = &swap,
        .min_pages_threshold = threshold
    };

    pthread_t th_cmd, th_blk;
    pthread_t th_cpu[DEFAULT_CPUS];
    CpuCtx cpu_ctx[DEFAULT_CPUS];

    pthread_create(&th_cmd, NULL, command_thread, &shared);
    pthread_create(&th_blk, NULL, blocked_thread, &shared);

    for (int i = 0; i < DEFAULT_CPUS; i++) {
        cpu_ctx[i].s = &shared;
        cpu_ctx[i].cpu_id = i;
        pthread_create(&th_cpu[i], NULL, cpu_thread, &cpu_ctx[i]);
    }

    // ============================
    // LOOP DE TEMPO
    // ============================

    while (running) {
        time_ms += TICKS_MS;
        usleep(TICKS_MS * 1000);

        if (time_ms % 1000 == 0)
            printf("[SIM] %.3f s elapsed\n", time_ms / 1000.0);
    }

    // ============================
    // SHUTDOWN LIMPO
    // ============================

    printf("[Scheduler] Stopping…\n");

    pthread_mutex_lock(&mutex_ready);
    pthread_cond_broadcast(&cond_ready);
    pthread_mutex_unlock(&mutex_ready);

    pthread_join(th_cmd, NULL);
    pthread_join(th_blk, NULL);
    for (int i = 0; i < DEFAULT_CPUS; i++)
        pthread_join(th_cpu[i], NULL);

    close(server_fd);
    unlink(SOCKET_PATH);

    pthread_mutex_destroy(&mutex_ready);
    pthread_mutex_destroy(&mutex_blocked);
    pthread_mutex_destroy(&mutex_frame);
    pthread_cond_destroy(&cond_ready);

    printf("[Scheduler] Shutdown complete.\n");
    return 0;
}
