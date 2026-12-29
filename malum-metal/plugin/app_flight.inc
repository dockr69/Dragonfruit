/* app_flight.inc - a program's command buffer in flight. Part of MalumV3DMetal.m, included by command_buffer.inc.
 *
 * -commit hands the passes over (mvk_plugin_app_hand_over) and returns, so that the program encodes while the GPU draws. The
 * back end has one job in flight: handing over the next one waits for it. Whatever touches memory it uses waits for it
 * there, too.
 *
 * Two queues of one thread each finish the command buffers in the order of their -commit. The first waits for the GPU,
 * then signals the events, presents the drawables and sets the status; no code of the program runs on it, so an encoder
 * may wait for it (rv_app_flight_drain). The second runs the program's handlers, which may block for as long as they
 * like. A command buffer that had nothing to hand over goes the same way while others are on it. 'noappflight' in the back
 * end's switches: -commit waits. */
extern void dispatch_once_f(long *once, void *ctx, void (*work)(void *));
enum { RV_APP_FLIGHTS = 64 }; /* as many as a queue has command buffers by default: then -commit waits for handlers */
static struct {
    MalumDispatchQueue finish, handlers;
    void *running; /* a group: command buffers the first queue has not finished */
    void *slots;
    int count; /* command buffers whose handlers have not all run */
} gAppFlight;
struct rv_app_flight {
    MalumV3DCommandBuffer *cb;
    BOOL slot;
    struct rv_handlers scheduled, completed;
};
static _Thread_local BOOL t_rvAppFinishing, t_rvAppHandlers;

static void rv_app_flight_open(void *unused) {
    (void)unused;
    void *const attr = dispatch_queue_attr_make_with_qos_class(NULL, 0x21 /* user interactive */, 0);
    gAppFlight.finish = dispatch_queue_create("com.malum.MalumV3DMetal.finish", attr);
    gAppFlight.handlers = dispatch_queue_create("com.malum.MalumV3DMetal.handlers", attr);
    gAppFlight.running = dispatch_group_create();
    gAppFlight.slots = dispatch_semaphore_create(RV_APP_FLIGHTS);
}
static void rv_app_run_handlers(void *ctx) {
    struct rv_app_flight *f = ctx;
    MalumV3DCommandBuffer *cb = f->cb;
    t_rvAppHandlers = YES;
    @autoreleasepool {
        rv_handlers_run(f->scheduled, cb, malum_invoke_block1);
        rv_cb_await_over(cb, 0);
        rv_handlers_run(f->completed, cb, malum_invoke_block1);
        __atomic_store_n(&cb->_rvOverlap, RV_OVERLAP_DONE, __ATOMIC_RELEASE);
        rv_cb_await_over(cb, 1);
        [cb release];
    }
    t_rvAppHandlers = NO;
    if (f->slot) dispatch_semaphore_signal(gAppFlight.slots);
    __atomic_sub_fetch(&gAppFlight.count, 1, __ATOMIC_ACQ_REL);
    free(f);
}
static void rv_app_finish(void *ctx) {
    struct rv_app_flight *f = ctx;
    MalumV3DCommandBuffer *cb = f->cb;
    t_rvAppFinishing = YES;
    @autoreleasepool {
        /* without the batch's lock, which the encoding thread needs. Meant is this one's job; if somebody who needed it
         * has run it, there may be a later one's */
        mvk_plugin_run_picture();
        rv_render_barrier(cb); /* they have run: only whether they failed */
        cb->_gpuEnd = rv_host_seconds();
        if (cb->_gpuStart == 0.0) cb->_gpuStart = cb->_gpuEnd;
        rv_cb_send_signals(cb);
        __atomic_store_n(&cb->_status, (NSUInteger)3, __ATOMIC_RELEASE);
        if (rv_cb_present(cb) && MALUM_GRAPHICS_DIAGNOSTICS) mfcs_perf_take(NULL); /* one frame of the log */
        f->scheduled = rv_handlers_take(&cb->_scheduled);
        f->completed = rv_handlers_take(&cb->_completed);
        rv_cb_unuse(cb);
        __atomic_store_n(&cb->_status, (NSUInteger)(cb->_rvErr[0] ? 5 : 4), __ATOMIC_RELEASE);
        __atomic_store_n(&cb->_rvOverlap, RV_OVERLAP_HANDLERS, __ATOMIC_RELEASE);
    }
    t_rvAppFinishing = NO;
    dispatch_async_f(gAppFlight.handlers, f, rv_app_run_handlers);
    dispatch_group_leave(gAppFlight.running);
}
/* What has been committed has run, and its events are signalled. Its handlers may not have been called. */
static void rv_app_flight_drain(void) {
    if (__atomic_load_n(&gAppFlight.count, __ATOMIC_ACQUIRE) && !t_rvAppFinishing)
        dispatch_group_wait(gAppFlight.running, ~(uint64_t)0);
}
/* YES: the rest of cb's -commit happens on the queues. */
static BOOL rv_app_hand_over(MalumV3DCommandBuffer *cb) {
    if (rv_cb_defers(cb) || cb->_rvCompletedGroup || cb->_status >= 2 || (gDisplay.cpu[0] && cb->_presentTex) ||
        !mvk_plugin_app_flight())
        return NO;
    static long once;
    dispatch_once_f(&once, NULL, rv_app_flight_open);
    if (!gAppFlight.finish || !gAppFlight.handlers || !gAppFlight.running || !gAppFlight.slots) return NO;
    struct rv_app_flight *f = calloc(1, sizeof *f);
    if (!f) return NO;
    /* not from a handler: the places are given back behind it */
    if (!t_rvAppHandlers) f->slot = !dispatch_semaphore_wait(gAppFlight.slots, ~(uint64_t)0);
    if (!mvk_plugin_app_hand_over(&cb->_renderTicket)) {
        rv_render_barrier(cb);
        if (!__atomic_load_n(&gAppFlight.count, __ATOMIC_ACQUIRE)) { /* nobody to queue behind */
            if (f->slot) dispatch_semaphore_signal(gAppFlight.slots);
            free(f);
            return NO;
        }
    }
    for (int i = 0; i < cb->_sigCount; ++i) { /* whether its passes fail or not */
        uint64_t *const promised = &((MalumV3DEvent *)cb->_sig[i].ev)->_rvPromised;
        uint64_t old = __atomic_load_n(promised, __ATOMIC_ACQUIRE);
        while (cb->_sig[i].value > old &&
               !__atomic_compare_exchange_n(promised, &old, cb->_sig[i].value, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    }
    f->cb = [cb retain];
    __atomic_add_fetch(&gAppFlight.count, 1, __ATOMIC_ACQ_REL);
    rv_overlap_begin(&cb->_rvOverlap);
    __atomic_store_n(&cb->_status, (NSUInteger)2, __ATOMIC_RELEASE);
    rv_handlers_run(rv_handlers_take(&cb->_committed), cb, malum_invoke_block1);
    dispatch_group_enter(gAppFlight.running);
    dispatch_async_f(gAppFlight.finish, f, rv_app_finish);
    return YES;
}
