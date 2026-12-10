/*
 * pipeline.c - ordered parallel pipeline.
 *
 *   producer (caller thread) -> N workers (any order) -> sink thread (in order)
 *
 * A fixed ring of slots bounds memory. Slot i%n is reused only after the sink
 * has finished with sequence number i, so the sink always sees slots in the
 * exact order the producer submitted them.
 */
#include "internal.h"

#include <stdlib.h>

struct worker_arg_s;
enum { S_FREE = 0, S_FILLING, S_QUEUED, S_WORKING, S_DONE };

struct pipeline {
    pthread_mutex_t mu;
    pthread_cond_t  cv_work, cv_sink, cv_free;

    plslot *slots;
    int     nslots;

    int    *queue;               /* ring of slot indices waiting for a worker */
    int     q_head, q_count;

    uint64_t acquired, submitted, sunk;
    int      stop;
    helc_status err;

    pl_work_fn work;
    pl_sink_fn sink;
    void      *ctx;

    pthread_t *workers;
    struct worker_arg_s *wargs;
    int        nworkers, started_workers;
    pthread_t  sink_thr;
    int        sink_started;
};

typedef struct worker_arg_s { pipeline *p; int tid; } worker_arg;

static void set_err_locked(pipeline *p, helc_status st)
{
    if (p->err == HELC_OK) p->err = st;
    pthread_cond_broadcast(&p->cv_work);
    pthread_cond_broadcast(&p->cv_sink);
    pthread_cond_broadcast(&p->cv_free);
}

void pl_fail(pipeline *p, helc_status st)
{
    pthread_mutex_lock(&p->mu);
    set_err_locked(p, st);
    pthread_mutex_unlock(&p->mu);
}

helc_status pl_error(pipeline *p)
{
    pthread_mutex_lock(&p->mu);
    helc_status e = p->err;
    pthread_mutex_unlock(&p->mu);
    return e;
}

static void *worker_main(void *arg)
{
    worker_arg *wa = arg;
    pipeline *p = wa->p;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (p->q_count == 0 && !p->stop && p->err == HELC_OK)
            pthread_cond_wait(&p->cv_work, &p->mu);
        if (p->err != HELC_OK || (p->q_count == 0 && p->stop)) {
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        int idx = p->queue[p->q_head];
        p->q_head = (p->q_head + 1) % p->nslots;
        p->q_count--;
        plslot *s = &p->slots[idx];
        s->state = S_WORKING;
        pthread_mutex_unlock(&p->mu);

        p->work(p->ctx, s, wa->tid);

        pthread_mutex_lock(&p->mu);
        s->state = S_DONE;
        pthread_cond_broadcast(&p->cv_sink);
        pthread_mutex_unlock(&p->mu);
    }
}

static void *sink_main(void *arg)
{
    pipeline *p = arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        int idx = (int)(p->sunk % (uint64_t)p->nslots);
        plslot *s = &p->slots[idx];
        while (!(s->state == S_DONE && s->seq == p->sunk) && p->err == HELC_OK &&
               !(p->stop && p->sunk >= p->submitted))
            pthread_cond_wait(&p->cv_sink, &p->mu);
        if (p->err != HELC_OK || !(s->state == S_DONE && s->seq == p->sunk)) {
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        pthread_mutex_unlock(&p->mu);

        helc_status st = p->sink(p->ctx, s);

        pthread_mutex_lock(&p->mu);
        if (st != HELC_OK) set_err_locked(p, st);
        s->state = S_FREE;
        p->sunk++;
        pthread_cond_broadcast(&p->cv_free);
        pthread_cond_broadcast(&p->cv_sink);
        pthread_mutex_unlock(&p->mu);
    }
}

pipeline *pl_new(int nworkers, pl_work_fn work, pl_sink_fn sink, void *ctx)
{
    if (nworkers < 1) nworkers = 1;
    pipeline *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->nslots = nworkers * 2 + 2;
    p->slots = calloc((size_t)p->nslots, sizeof *p->slots);
    p->queue = calloc((size_t)p->nslots, sizeof *p->queue);
    p->workers = calloc((size_t)nworkers, sizeof *p->workers);
    p->wargs = calloc((size_t)nworkers, sizeof *p->wargs);
    if (!p->slots || !p->queue || !p->workers || !p->wargs) {
        free(p->slots); free(p->queue); free(p->workers); free(p->wargs); free(p);
        return NULL;
    }
    p->nworkers = nworkers;
    p->work = work;
    p->sink = sink;
    p->ctx = ctx;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv_work, NULL);
    pthread_cond_init(&p->cv_sink, NULL);
    pthread_cond_init(&p->cv_free, NULL);

    for (int i = 0; i < nworkers; i++) {
        p->wargs[i].p = p;
        p->wargs[i].tid = i;
        if (pthread_create(&p->workers[i], NULL, worker_main, &p->wargs[i]) != 0) {
            pl_fail(p, HELC_ERR_NOMEM);
            break;
        }
        p->started_workers++;
    }
    if (pthread_create(&p->sink_thr, NULL, sink_main, p) != 0)
        pl_fail(p, HELC_ERR_NOMEM);
    else
        p->sink_started = 1;
    return p;
}

plslot *pl_acquire(pipeline *p)
{
    pthread_mutex_lock(&p->mu);
    int idx = (int)(p->acquired % (uint64_t)p->nslots);
    plslot *s = &p->slots[idx];
    while (s->state != S_FREE && p->err == HELC_OK)
        pthread_cond_wait(&p->cv_free, &p->mu);
    if (p->err != HELC_OK) {
        pthread_mutex_unlock(&p->mu);
        return NULL;
    }
    s->state = S_FILLING;
    s->seq = p->acquired++;
    s->in.len = s->out.len = s->name.len = 0;
    s->raw = 0;
    s->force_store = 0;
    s->aux = 0;
    s->type = 0;
    pthread_mutex_unlock(&p->mu);
    return s;
}

void pl_submit(pipeline *p, plslot *s)
{
    pthread_mutex_lock(&p->mu);
    s->state = S_QUEUED;
    int idx = (int)(s - p->slots);
    p->queue[(p->q_head + p->q_count) % p->nslots] = idx;
    p->q_count++;
    p->submitted++;
    pthread_cond_signal(&p->cv_work);
    pthread_mutex_unlock(&p->mu);
}

helc_status pl_finish(pipeline *p)
{
    pthread_mutex_lock(&p->mu);
    p->stop = 1;
    pthread_cond_broadcast(&p->cv_work);
    pthread_cond_broadcast(&p->cv_sink);
    pthread_mutex_unlock(&p->mu);

    for (int i = 0; i < p->started_workers; i++) pthread_join(p->workers[i], NULL);
    if (p->sink_started) pthread_join(p->sink_thr, NULL);

    helc_status e = p->err;
    for (int i = 0; i < p->nslots; i++) {
        hbuf_free(&p->slots[i].in);
        hbuf_free(&p->slots[i].out);
        hbuf_free(&p->slots[i].name);
    }
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv_work);
    pthread_cond_destroy(&p->cv_sink);
    pthread_cond_destroy(&p->cv_free);
    free(p->slots);
    free(p->queue);
    free(p->workers);
    free(p->wargs);
    free(p);
    return e;
}
