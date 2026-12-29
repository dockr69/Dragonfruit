// Host test of asynchronous command buffers (MALUM_ASYNC_CB=1): loads the bundle and drives its queue without a GPU.
// As in deferred_test.m the work is made visible by a blit command of the test's own, a CPU copy. A second one waits
// until the test lets it go on: what a slow GPU job is to the program.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdatomic.h>

static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL good = (c);                                                                               \
        fails += !good;                                                                                      \
        printf(good ? "ok   " : "FAIL ");                                                                    \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
    } while (0)
@interface NSObject (SPI)
- (id)newBufferWithIOSurface:(IOSurfaceRef)s;
@end
static dispatch_semaphore_t gate;
static atomic_int running, freed;

@interface Watch : NSObject
@end
@implementation Watch
- (void)dealloc {
    atomic_fetch_add(&freed, 1);
}
@end

static id<MTLBuffer> buffer(id dev) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @1024, (id)kIOSurfaceHeight : @4, (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
    });
    id<MTLBuffer> b = [dev newBufferWithIOSurface:s];
    CFRelease(s);
    memset(b.contents, 0, b.length);
    return b;
}
static void copy(id<MTLCommandBuffer> cb, id src, NSUInteger so, id dst, NSUInteger to, NSUInteger n) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    ((void (*)(id, SEL, id, NSUInteger, id, NSUInteger, NSUInteger))objc_msgSend)(
        e, sel_registerName("rvTestCopy:from:to:at:size:"), src, so, dst, to, n);
    [e endEncoding];
}
static void hold(id<MTLCommandBuffer> cb) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    ((void (*)(id, SEL))objc_msgSend)(e, sel_registerName("rvTestHold"));
    [e endEncoding];
}
static BOOL soon(BOOL (^c)(void)) {
    for (int i = 0; i < 5000 && !c(); ++i)
        usleep(1000);
    return c();
}
/* -waitUntilCompleted that a hang cannot take the test with */
static BOOL done(id<MTLCommandBuffer> cb) {
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
      [cb waitUntilCompleted];
      dispatch_semaphore_signal(s);
    });
    return !dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

static void commit_returns(id dev, id<MTLBuffer> v) {
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> a = buffer(dev);
    volatile uint8_t *p = a.contents;
    __block atomic_int handled = 0;
    id<MTLCommandBuffer> one = [q commandBuffer], two = [q commandBuffer];
    hold(one);
    copy(one, v, 1, a, 0, 1);
    [one addCompletedHandler:^(id<MTLCommandBuffer> c) {
      usleep(20000);
      atomic_store(&handled, p[0] == 1 && c.status == MTLCommandBufferStatusCompleted ? 1 : 2);
    }];
    [one commit];
    CHECK(soon(^{ return (BOOL)(atomic_load(&running) == 1); }), "the work runs on another thread");
    copy(two, v, 2, a, 0, 1);
    copy(two, a, 0, a, 1, 1);
    [two commit];
    CHECK(!p[0] && one.status < MTLCommandBufferStatusCompleted && two.status == MTLCommandBufferStatusCommitted,
          "-commit returned, and the next was encoded, while the first runs");
    dispatch_semaphore_signal(gate);
    CHECK(done(one) && atomic_load(&handled) == 1, "-waitUntilCompleted: its handler has run, and saw the result");
    CHECK(done(two) && p[0] == 2 && p[1] == 2, "the second ran after the first");
}
static void order(id dev, id<MTLBuffer> v) {
    id<MTLCommandQueue> q = [dev newCommandQueueWithMaxCommandBufferCount:3];
    id<MTLBuffer> a = buffer(dev);
    NSMutableArray *seen = [NSMutableArray array];
    id<MTLCommandBuffer> last = nil;
    /* a chain: each copies the byte before it, so one out of turn breaks the rest */
    copy(last = [q commandBuffer], v, 77, a, 0, 1);
    [last commit];
    for (int i = 1; i <= 1000; ++i) @autoreleasepool {
        last = [q commandBuffer];
        copy(last, a, (NSUInteger)i - 1, a, (NSUInteger)i, 1);
        [last addCompletedHandler:^(id<MTLCommandBuffer> c) {
          (void)c;
          @synchronized(seen) { [seen addObject:@(i)]; }
        }];
        [last commit];
    }
    BOOL right = done(last) && ((uint8_t *)a.contents)[1000] == 77 && seen.count == 1000;
    for (int i = 0; right && i < 1000; ++i)
        right = [seen[(NSUInteger)i] intValue] == i + 1;
    CHECK(right, "1000 command buffers, three at a time: in order, handlers too");

    id<MTLCommandBuffer> first = [q commandBuffer], second = [q commandBuffer];
    copy(first, v, 5, a, 0, 1);
    copy(second, v, 6, a, 0, 1);
    [first enqueue], [second enqueue];
    [second commit];
    usleep(20000);
    CHECK(second.status < MTLCommandBufferStatusCompleted, "one that was enqueued later waits for the earlier");
    [first commit];
    CHECK(done(second) && ((uint8_t *)a.contents)[0] == 6, "both ran in the order of -enqueue");

    for (int i = 0; i < 10; ++i) @autoreleasepool { copy([q commandBuffer], v, 9, a, 0, 1); }
    copy(last = [q commandBuffer], v, 8, a, 2, 1);
    [last commit];
    CHECK(done(last) && ((uint8_t *)a.contents)[0] == 6 && ((uint8_t *)a.contents)[2] == 8,
          "command buffers that never were committed neither run nor take a place");
}
static void events(id dev, id<MTLBuffer> v) {
    id<MTLCommandQueue> q = [dev newCommandQueue], r = [dev newCommandQueue];
    id<MTLBuffer> a = buffer(dev);
    volatile uint8_t *p = a.contents;
    id<MTLEvent> e = [dev newEvent];
    id<MTLSharedEvent> s = [dev newSharedEvent];
    id<MTLCommandBuffer> reader = [r commandBuffer], writer = [q commandBuffer];
    [reader encodeWaitForEvent:e value:1];
    copy(reader, a, 0, a, 1, 1);
    [reader commit];
    [writer encodeWaitForEvent:s value:1];
    copy(writer, v, 3, a, 0, 1);
    [writer encodeSignalEvent:e value:1];
    [writer commit];
    usleep(20000);
    CHECK(!p[0] && !p[1] && s.signaledValue == 0, "two queues wait, one for the CPU and one for the other");
    s.signaledValue = 1;
    CHECK(done(reader) && done(writer) && p[0] == 3 && p[1] == 3, "the CPU's signal lets both run, in order");
}
static void lifetime(id dev, id<MTLBuffer> v) {
    const int before = atomic_load(&freed);
    static const char key;
    id<MTLBuffer> a = buffer(dev);
    @autoreleasepool {
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLBuffer> t = buffer(dev);
        objc_setAssociatedObject(t, &key, [Watch new], OBJC_ASSOCIATION_RETAIN);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        hold(cb);
        copy(cb, v, 4, t, 0, 1);
        copy(cb, t, 0, a, 0, 1);
        [cb commit];
    }
    usleep(20000);
    CHECK(atomic_load(&freed) == before, "a buffer that the program let go stays while its work is due");
    dispatch_semaphore_signal(gate);
    CHECK(soon(^{ return (BOOL)(atomic_load(&freed) == before + 1); }) && ((uint8_t *)a.contents)[0] == 4,
          "the work ran without the program's references, then the buffer went");
}
static void threads(id dev, id<MTLBuffer> v) {
    id<MTLCommandQueue> q = [dev newCommandQueueWithMaxCommandBufferCount:4];
    id<MTLBuffer> a = buffer(dev);
    __block atomic_int handled = 0;
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
      dispatch_apply(8, dispatch_get_global_queue(0, 0), ^(size_t t) {
        for (NSUInteger i = 0; i < 200; ++i) @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            copy(cb, v, 1 + t, a, t * 200 + i, 1);
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
              (void)c;
              atomic_fetch_add(&handled, 1);
            }];
            [cb commit];
            if (i % 50 == 49) [cb waitUntilCompleted];
        }
      });
      dispatch_semaphore_signal(s);
    });
    BOOL right = !dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC));
    for (NSUInteger i = 0; right && i < 1600; ++i)
        right = ((uint8_t *)a.contents)[i] == 1 + i / 200;
    CHECK(right && atomic_load(&handled) == 1600, "eight threads commit 1600 to one queue");
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    setenv("MALUM_ASYNC_CB", "1", 1);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        gate = dispatch_semaphore_create(0);
        Class blit = objc_getClass("MalumV3DBlitCommandEncoder");
        class_addMethod(blit, sel_registerName("rvTestCopy:from:to:at:size:"),
                        imp_implementationWithBlock(^(id me, id src, NSUInteger so, id dst, NSUInteger to, NSUInteger n) {
                          (void)me;
                          memcpy((uint8_t *)[dst contents] + to, (const uint8_t *)[src contents] + so, n);
                        }),
                        "v@:@Q@QQ");
        class_addMethod(blit, sel_registerName("rvTestHold"), imp_implementationWithBlock(^(id me) {
                          (void)me;
                          atomic_fetch_add(&running, 1);
                          dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
                          atomic_fetch_sub(&running, 1);
                        }),
                        "v@:");
        id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
        id<MTLBuffer> v = buffer(dev); /* byte i holds i */
        for (int i = 0; i < 256; ++i)
            ((uint8_t *)v.contents)[i] = (uint8_t)i;
        commit_returns(dev, v);
        order(dev, v);
        events(dev, v);
        lifetime(dev, v);
        threads(dev, v);
    }
    printf(fails ? "%d FAILED\n" : "PASSED\n", fails);
    return fails != 0;
}
