/* What is handed over (mvk_batch_hand_over): each job has the passes of one batch, which another thread submits and waits
 * for while the next ones are encoded. They run one after the other, in their order. WindowServer has one at a time; a
 * program up to FLIGHTS: Minecraft commits twice a picture, and with one it waited at the second for all of the first.
 * Nothing the batch submits runs beside them: whoever submits, or needs what one of them writes, comes here first
 * (mvk_flight_run) and runs them or waits for their end.
 *
 * Running takes no lock of the batch, so a thread that holds that one may wait here. */
#include "mvk.h"

enum { FLIGHTS = 4 };
static struct {
    pthread_mutex_t lock; /* taken with the batch's held, never the other way round */
    pthread_cond_t ended;
    struct mvk_job job[FLIGHTS]; /* a ring: 'count' from 'first' on */
    uint32_t first, count;
    bool running;  /* the first, by some thread */
    uint64_t ends; /* jobs that have ended */
} flight = {.lock = PTHREAD_MUTEX_INITIALIZER, .ended = PTHREAD_COND_INITIALIZER};

void mvk_job_free(struct mvk_job *j) {
    free(j->use), free(j->cb), free(j->pass), free(j->wrote), free(j->held);
    memset(j, 0, sizeof *j);
}
void mvk_flight_hand_over(struct mvk_job *j) {
    pthread_mutex_lock(&flight.lock);
    flight.job[(flight.first + flight.count++) % FLIGHTS] = *j;
    pthread_mutex_unlock(&flight.lock);
    memset(j, 0, sizeof *j);
}
static void run(struct mvk_job *j) {
    char why[300] = "no memory";
    struct mvk_use **uses = malloc(j->uses * sizeof *uses);
    for (uint32_t i = 0; uses && i < j->uses; i++)
        uses[i] = &j->use[i];
    const bool ok = uses && (!j->cbs || mvk_run_many(uses, j->uses, j->cb, j->cbs, why, sizeof why));
    free(uses);
    if (!ok) {
        mvk_lasting_drop(); /* what was to fill them has not run */
        mvk_batch_failed();
        fprintf(stderr, "[malum:vk] a picture of %u passes failed: %s\n", j->passes, why);
    }
    for (uint32_t i = 0; i < j->passes; i++) {
        const struct mfrp_output *o = &j->pass[i].output;
        if (o->mark) o->mark(o->sid, o->width, o->height, 0, 0, ok ? o->width : 0, ok ? o->height : 0);
        if (!ok && j->pass[i].ticket) j->pass[i].ticket->failed = 1;
    }
    for (uint32_t i = 0; i < j->uses; i++)
        mvk_use_end(&j->use[i]);
    mvk_lasting_collect(j->number);
}
/* The first job ends: run here, or by the thread that has it. With the lock, which it lets go meanwhile. */
static void end_first(void) {
    if (!flight.running) {
        struct mvk_job *j = &flight.job[flight.first];
        flight.running = true;
        pthread_mutex_unlock(&flight.lock);
        run(j);
        pthread_mutex_lock(&flight.lock);
        mvk_job_free(j);
        flight.first = (flight.first + 1) % FLIGHTS;
        flight.count--, flight.ends++;
        flight.running = false;
        pthread_cond_broadcast(&flight.ended);
        return;
    }
    const uint64_t start = mvk_now(), ends = flight.ends;
    while (flight.ends == ends)
        pthread_cond_wait(&flight.ended, &flight.lock);
    MVK_COUNT(joined, 1);
    MVK_COUNT(joined_ns, mvk_now() - start);
}
static void leave_at_most(uint32_t n) {
    pthread_mutex_lock(&flight.lock);
    while (flight.count > n)
        end_first();
    pthread_mutex_unlock(&flight.lock);
}
void mvk_flight_run(void) {
    leave_at_most(0);
}
void mvk_flight_room(void) {
    leave_at_most(mvk_batch_wanted() ? 0 : FLIGHTS - 1);
}
void mvk_flight_run_first(void) {
    pthread_mutex_lock(&flight.lock);
    if (flight.count) end_first();
    pthread_mutex_unlock(&flight.lock);
}
bool mvk_flight_has(const struct mfrp_ticket *ticket) {
    bool has = false;
    pthread_mutex_lock(&flight.lock);
    for (uint32_t n = 0; n < flight.count; n++) {
        const struct mvk_job *j = &flight.job[(flight.first + n) % FLIGHTS];
        for (uint32_t i = 0; !has && i < j->passes; i++)
            has = j->pass[i].ticket == ticket;
    }
    pthread_mutex_unlock(&flight.lock);
    return has;
}
bool mvk_flight_uses(const struct mvk_bo *bo, bool only_writes) {
    bool uses = false;
    pthread_mutex_lock(&flight.lock);
    for (uint32_t n = 0; n < flight.count; n++) {
        const struct mvk_job *j = &flight.job[(flight.first + n) % FLIGHTS];
        for (uint32_t i = 0; !uses && i < j->writes; i++)
            uses = j->wrote[i].buffer == bo->buffer || (bo->id && j->wrote[i].surface == bo->id);
        for (uint32_t i = 0; !only_writes && !uses && i < j->holds; i++)
            uses = j->held[i] == bo->buffer;
    }
    pthread_mutex_unlock(&flight.lock);
    return uses;
}
