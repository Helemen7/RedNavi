// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal I/O (macOS 13): file handles, I/O command queues and command buffers that load a file range into a buffer, a texture or plain memory. The reads are plain pread calls run on a
// dispatch queue, and a loaded buffer or texture gets its bytes through the same host paths a client's own memcpy or replaceRegion would. Compressed files are the ones Metal's own
// MTLIOCreateCompressionContext writes: a 24-byte header (magic 0xbadc0fee, chunk size, chunk count) and one 24-byte entry per chunk (compressed flag, file offset, stored size), the chunks
// compressed one by one with Apple's compression library, zlib, LZFSE, raw LZ4 blocks (COMPRESSION_LZ4_RAW, not the framed COMPRESSION_LZ4), LZMA or LZBitmap by the method number (format read off files of the real API, 2026-12-05).
// The same feature exists in darrenintr's fork (credited in the README); this one is written for this plug-in's classes.

#if __has_include(<Metal/MTLIOCommandQueue.h>)
#include <compression.h>

static NSError *rn_io_error(MTLIOError code, NSString *msg, int cause) {
    NSMutableDictionary *info = [@{NSLocalizedDescriptionKey: msg} mutableCopy];
    if (cause) info[NSUnderlyingErrorKey] = [NSError errorWithDomain:NSPOSIXErrorDomain code:cause userInfo:nil];
    return [NSError errorWithDomain:MTLIOErrorDomain code:code userInfo:info];
}

#define RN_IO_MAGIC 0xbadc0feeull
typedef struct { uint64_t compressed, offset, stored; } rn_io_chunk;

@interface RedNaviMTLIOFile : NSObject {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    int fd_;
    int method_;                                     // -1: not compressed
    uint64_t chunkSize_, nchunks_, size_;            // size_: bytes of the (uncompressed) content
    rn_io_chunk *chunks_;
}
- (int)read:(void *)dst size:(size_t)n at:(uint64_t)off;   // 0 or an errno value
@end

static int rn_io_pread(int fd, void *dst, size_t n, uint64_t off) {
    uint8_t *p = dst;
    while (n) {
        ssize_t r = pread(fd, p, MIN(n, (size_t)INT_MAX), (off_t)off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return r == 0 ? EIO : errno;
        p += r; n -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}
static BOOL rn_io_algorithm(int method, compression_algorithm *a) {
    static const compression_algorithm t[] = {COMPRESSION_ZLIB, COMPRESSION_LZFSE, COMPRESSION_LZ4_RAW, COMPRESSION_LZMA, COMPRESSION_LZBITMAP};
    if (method < 0 || method > 4) return NO;
    *a = t[method]; return YES;
}

@implementation RedNaviMTLIOFile
+ (void)load { Protocol *p = objc_getProtocol("MTLIOFileHandle"); if (p) class_addProtocol(self, p); }
- (instancetype)initWithDevice:(id<MTLDevice>)d url:(NSURL *)url method:(int)method error:(NSError **)error {
    if (!(self = [super init])) return nil;
    dev_ = d; method_ = method; fd_ = -1;
    if (!url.isFileURL || (fd_ = open(url.path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC)) < 0) {
        if (error) *error = rn_io_error(MTLIOErrorURLInvalid, @"Cannot open the file", errno);
        return nil;
    }
    struct stat st;
    if (fstat(fd_, &st) != 0) { if (error) *error = rn_io_error(MTLIOErrorInternal, @"Cannot stat the file", errno); return nil; }
    size_ = (uint64_t)st.st_size;
    if (method >= 0) {
        compression_algorithm alg;
        uint64_t h[3];
        if (!rn_io_algorithm(method, &alg) || size_ < sizeof h || rn_io_pread(fd_, h, sizeof h, 0) || h[0] != RN_IO_MAGIC || !h[1] || h[2] > (size_ - sizeof h) / sizeof(rn_io_chunk)) {
            if (error) *error = rn_io_error(MTLIOErrorInternal, @"Not a Metal I/O compressed file of that method", 0);
            return nil;
        }
        chunkSize_ = h[1]; nchunks_ = h[2];
        chunks_ = calloc(nchunks_ ? nchunks_ : 1, sizeof(rn_io_chunk));
        if (!chunks_ || rn_io_pread(fd_, chunks_, nchunks_ * sizeof(rn_io_chunk), sizeof h)) { if (error) *error = rn_io_error(MTLIOErrorInternal, @"Cannot read the chunk table", 0); return nil; }
        // The content size: all chunks are chunkSize_ long but the last, whose length is not stored; it is found when it is decoded (see -read), so the size is an upper bound here.
        size_ = nchunks_ * chunkSize_;
    }
    return self;
}
- (void)dealloc { if (fd_ >= 0) close(fd_); free(chunks_); }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (int)read:(void *)dst size:(size_t)n at:(uint64_t)off {
    if (method_ < 0) return rn_io_pread(fd_, dst, n, off);
    compression_algorithm alg; rn_io_algorithm(method_, &alg);
    uint8_t *out = dst;
    uint8_t *plain = malloc(chunkSize_), *stored = malloc(chunkSize_ + 64);
    int rc = 0;
    while (n && !rc) {
        const uint64_t ci = off / chunkSize_, in = off % chunkSize_;
        if (ci >= nchunks_) { rc = EIO; break; }
        const rn_io_chunk c = chunks_[ci];
        size_t got;
        if (!c.compressed) {
            if (c.stored > chunkSize_ || (rc = rn_io_pread(fd_, plain, c.stored, c.offset))) { rc = rc ?: EIO; break; }
            got = c.stored;
        } else {
            if (c.stored > chunkSize_ + 64) { rc = EIO; break; }
            if ((rc = rn_io_pread(fd_, stored, c.stored, c.offset))) break;
            got = compression_decode_buffer(plain, chunkSize_, stored, c.stored, NULL, alg);
            if (!got) { rc = EIO; break; }
        }
        if (in >= got) { rc = EIO; break; }
        const size_t take = MIN((size_t)(got - in), n);
        memcpy(out, plain + in, take);
        out += take; n -= take; off += take;
    }
    free(plain); free(stored);
    return rc;
}
@end

@interface RedNaviMTLIOBuffer : NSObject {
@public
    id<MTLDevice> dev_;
    __weak id queue_;
    dispatch_queue_t runq_;
    NSString *label_;
    NSMutableArray<void (^)(RedNaviMTLIOBuffer *)> *ops_;      // each returns by setting error_
    NSMutableArray *handlers_;
    NSMutableArray *statusWrites_;                   // pairs: buffer, offset
    NSError *error_;
    atomic_int status_;                              // MTLIOStatus
    atomic_bool cancel_;
    BOOL committed_;
    dispatch_semaphore_t done_;
}
@end

@implementation RedNaviMTLIOBuffer
+ (void)load { Protocol *p = objc_getProtocol("MTLIOCommandBuffer"); if (p) class_addProtocol(self, p); }
- (instancetype)initWithDevice:(id<MTLDevice>)d queue:(dispatch_queue_t)q {
    if (!(self = [super init])) return nil;
    dev_ = d; runq_ = q; ops_ = [NSMutableArray new]; handlers_ = [NSMutableArray new]; statusWrites_ = [NSMutableArray new];
    done_ = dispatch_semaphore_create(0);
    return self;
}
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLIOStatus)status { return (MTLIOStatus)atomic_load(&status_); }
- (NSError *)error { return error_; }
- (void)addCompletedHandler:(MTLIOCommandBufferHandler)b { @synchronized (self) { if (!committed_) [handlers_ addObject:[b copy]]; } }
- (void)addOp:(void (^)(RedNaviMTLIOBuffer *))op { @synchronized (self) { if (!committed_) [ops_ addObject:[op copy]]; } }
- (void)fail:(NSError *)e { if (!error_) error_ = e; }
- (void)loadBytes:(void *)ptr size:(NSUInteger)size sourceHandle:(id<MTLIOFileHandle>)h sourceHandleOffset:(NSUInteger)off {
    [self addOp:^(RedNaviMTLIOBuffer *b) {
        int rc = [(RedNaviMTLIOFile *)h read:ptr size:size at:off];
        if (rc) [b fail:rn_io_error(MTLIOErrorInternal, @"Read failed", rc)];
    }];
}
- (void)loadBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)boff size:(NSUInteger)size sourceHandle:(id<MTLIOFileHandle>)h sourceHandleOffset:(NSUInteger)off {
    [self addOp:^(RedNaviMTLIOBuffer *b) {
        if (boff > buf.length || size > buf.length - boff) { [b fail:rn_io_error(MTLIOErrorInternal, @"Range outside the buffer", EINVAL)]; return; }
        int rc = [(RedNaviMTLIOFile *)h read:(uint8_t *)buf.contents + boff size:size at:off];
        if (rc) [b fail:rn_io_error(MTLIOErrorInternal, @"Read failed", rc)];
        else if ([buf respondsToSelector:@selector(didModifyRange:)] && buf.storageMode == MTLStorageModeManaged) [buf didModifyRange:NSMakeRange(boff, size)];
    }];
}
- (void)loadTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level size:(MTLSize)size sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
  destinationOrigin:(MTLOrigin)origin sourceHandle:(id<MTLIOFileHandle>)h sourceHandleOffset:(NSUInteger)off {
    [self addOp:^(RedNaviMTLIOBuffer *b) {
        const NSUInteger rows = size.height ? size.height : 1, depth = size.depth ? size.depth : 1;
        NSUInteger total = bpi ? bpi * (depth - 1) + bpr * rows : bpr * rows;
        if (!bpr || !total) { [b fail:rn_io_error(MTLIOErrorInternal, @"Bad texture load size", EINVAL)]; return; }
        void *tmp = malloc(total);
        int rc = tmp ? [(RedNaviMTLIOFile *)h read:tmp size:total at:off] : ENOMEM;
        if (rc) [b fail:rn_io_error(MTLIOErrorInternal, @"Read failed", rc)];
        else [tex replaceRegion:MTLRegionMake3D(origin.x, origin.y, origin.z, size.width, size.height, size.depth) mipmapLevel:level slice:slice withBytes:tmp bytesPerRow:bpr bytesPerImage:bpi];
        free(tmp);
    }];
}
- (void)copyStatusToBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off { @synchronized (self) { if (!committed_) [statusWrites_ addObject:@[buf, @(off)]]; } }
- (void)waitForEvent:(id<MTLSharedEvent>)ev value:(uint64_t)v { [self addOp:^(RedNaviMTLIOBuffer *b) { if (![ev waitUntilSignaledValue:v timeoutMS:UINT64_MAX / 2]) [b fail:rn_io_error(MTLIOErrorInternal, @"Event wait timed out", 0)]; }]; }
- (void)signalEvent:(id<MTLSharedEvent>)ev value:(uint64_t)v { [self addOp:^(RedNaviMTLIOBuffer *b) { (void)b; ev.signaledValue = v; }]; }
- (void)addBarrier { [self addOp:^(RedNaviMTLIOBuffer *b) { (void)b; }]; }   // the buffer's commands run one after the other
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (void)tryCancel { atomic_store(&cancel_, true); }
- (void)enqueue {}
- (void)commit {
    @synchronized (self) { if (committed_) return; committed_ = YES; }
    dispatch_async(runq_, ^{
        atomic_store(&self->status_, MTLIOStatusPending);
        for (void (^op)(RedNaviMTLIOBuffer *) in self->ops_) {
            if (atomic_load(&self->cancel_) || self->error_) break;
            op(self);
        }
        const MTLIOStatus st = atomic_load(&self->cancel_) ? MTLIOStatusCancelled : self->error_ ? MTLIOStatusError : MTLIOStatusComplete;
        atomic_store(&self->status_, st);
        for (NSArray *w in self->statusWrites_) {
            id<MTLBuffer> b = w[0]; const NSUInteger o = [w[1] unsignedIntegerValue];
            if (o + sizeof(uint32_t) <= b.length) *(uint32_t *)((uint8_t *)b.contents + o) = (uint32_t)st;
        }
        for (MTLIOCommandBufferHandler hd in self->handlers_) hd((id)self);
        dispatch_semaphore_signal(self->done_);
    });
}
- (void)waitUntilCompleted {
    if (!committed_) return;
    dispatch_semaphore_wait(done_, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(done_);
}
@end

@interface RedNaviMTLIOQueue : NSObject {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    dispatch_queue_t q_;
}
@end
@implementation RedNaviMTLIOQueue
+ (void)load { Protocol *p = objc_getProtocol("MTLIOCommandQueue"); if (p) class_addProtocol(self, p); }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (void)enqueueBarrier {}
- (id)commandBuffer { return [[RedNaviMTLIOBuffer alloc] initWithDevice:dev_ queue:q_]; }
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
@end

static void rn_install_io(Class k) {
    class_addMethod(k, sel_registerName("newIOCommandQueueWithDescriptor:error:"), imp_implementationWithBlock(^uintptr_t(id self, MTLIOCommandQueueDescriptor *d, NSError **err) {
        if (err) *err = nil;
        if (!rn_gate()) return 0;
        RedNaviMTLIOQueue *q = [RedNaviMTLIOQueue new];
        q->dev_ = self;
        const BOOL serial = d.type == MTLIOCommandQueueTypeSerial;
        q->q_ = dispatch_queue_create("org.rednavi.metal.io", serial ? DISPATCH_QUEUE_SERIAL : DISPATCH_QUEUE_CONCURRENT);
        return (uintptr_t)CFBridgingRetain(q);
    }), "@32@0:8@16^@24");
    const char *plain[] = {"newIOFileHandleWithURL:error:", "newIOHandleWithURL:error:"};
    const char *packed[] = {"newIOFileHandleWithURL:compressionMethod:error:", "newIOHandleWithURL:compressionMethod:error:"};
    for (int i = 0; i < 2; i++) {
        class_addMethod(k, sel_registerName(plain[i]), imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, NSError **err) {
            if (err) *err = nil;
            if (!rn_gate()) return 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLIOFile alloc] initWithDevice:self url:url method:-1 error:err]);
        }), "@32@0:8@16^@24");
        class_addMethod(k, sel_registerName(packed[i]), imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, NSInteger method, NSError **err) {
            if (err) *err = nil;
            if (!rn_gate()) return 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLIOFile alloc] initWithDevice:self url:url method:(int)method error:err]);
        }), "@40@0:8@16q24^@32");
    }
}
#endif
