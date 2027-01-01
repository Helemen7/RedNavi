// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Mateusz Bierowiec and RedNavi contributors
//
// Decodes the public conformance clips of VP9 and AV1 through VideoToolbox and compares the MD5 of every frame with the published one, so a wrong sample anywhere is found
// without another decoder on the machine.
//
//   vt_vector_test [--async] [--wrong] [--headers] [--loop seconds] [--save directory] clip...
//
// The clips are IVF or WebM/Matroska files. The sums lie next to them: clip.md5 (libaom's, one line a frame) or clip.framemd5 (FFmpeg's, from tests/ref/fate).
//   AV1  https://storage.googleapis.com/aom-test-data/NAME and NAME.md5
//   VP9  https://fate-suite.ffmpeg.org/vp9-test-vectors/NAME, sums in FFmpeg's tests/ref/fate/vp9-*
// The session must be a hardware one; a clip whose stream changes gets a new session at the change, as in a player. --async hands over the packets without waiting for each
// frame, as players do. --save writes the frames that were compared, clip.yuv. --wrong changes one bit of every frame before the sum, so every frame must differ.
// --loop decodes the clips again and again.
// --headers only reads the clips and prints what their headers say, without the card.
// The exit status is 0 if every frame of every clip is right.
// Build: clang -O2 -fobjc-arc -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Metal tools/vt_vector_test.m -o vt_vector_test
#pragma clang diagnostic ignored "-Wdeprecated-declarations"        // MD5: the published sums are
#import <CommonCrypto/CommonDigest.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>

static bool flip, headers, async;
static NSString *saveTo;

// ---- containers ----

@interface Clip : NSObject
@property NSString *name;
@property NSMutableArray<NSData *> *packets;
@property FourCharCode codec;                       // vp09 or av01
@property uint32_t width, height;
@property NSArray<NSString *> *sums;
@end
@implementation Clip
@end

static uint32_t le(const uint8_t *p, int n) { uint32_t v = 0; while (n--) v = v << 8 | p[n]; return v; }

static bool readIvf(Clip *c, NSData *d) {
    const uint8_t *p = d.bytes; const size_t n = d.length;
    if (n < 32 || memcmp(p, "DKIF", 4)) return false;
    c.codec = !memcmp(p + 8, "VP90", 4) ? 'vp09' : !memcmp(p + 8, "AV01", 4) ? 'av01' : 0;
    c.width = le(p + 12, 2); c.height = le(p + 14, 2);
    for (size_t at = le(p + 6, 2); at + 12 <= n;) {
        const size_t size = le(p + at, 4); at += 12;
        if (size > n - at) return false;
        [c.packets addObject:[d subdataWithRange:NSMakeRange(at, size)]]; at += size;
    }
    return c.codec != 0;
}

// An EBML number: the length is in the leading zeros of the first byte. IDs keep the marker bit, sizes lose it; a size of all ones is "unknown".
static int ebml(const uint8_t *p, size_t left, bool id, uint64_t *out) {
    if (!left || !p[0]) return 0;
    const int len = __builtin_clz((uint32_t)p[0]) - 23;
    if ((size_t)len > left) return 0;
    const uint8_t low = (uint8_t)(0xffu >> len); uint64_t v = id ? p[0] : p[0] & low; bool ones = (p[0] & low) == low;
    for (int i = 1; i < len; i++) { v = v << 8 | p[i]; ones = ones && p[i] == 0xff; }
    *out = !id && ones ? UINT64_MAX : v;
    return len;
}

static bool readMatroska(Clip *c, NSData *d, size_t at, size_t end) {
    const uint8_t *p = d.bytes;
    while (at < end) {
        uint64_t id, size;
        int n = ebml(p + at, end - at, true, &id); if (!n) return false; at += (size_t)n;
        n = ebml(p + at, end - at, false, &size); if (!n) return false; at += (size_t)n;
        if (size > end - at) { if (size != UINT64_MAX) return false; size = end - at; }
        const size_t to = at + (size_t)size;
        switch (id) {
            case 0x18538067: case 0x1F43B675: case 0xA0: case 0x1654AE6B: case 0xAE: case 0xE0:      // Segment, Cluster, BlockGroup, Tracks, TrackEntry, Video
                if (!readMatroska(c, d, at, to)) return false;
                break;
            case 0x86: c.codec = size >= 5 && !memcmp(p + at, "V_VP9", 5) ? 'vp09' : size >= 5 && !memcmp(p + at, "V_AV1", 5) ? 'av01' : 0; break;
            case 0xB0: case 0xBA: {                                                                 // PixelWidth, PixelHeight
                uint32_t v = 0; for (size_t i = at; i < to; i++) v = v << 8 | p[i];
                if (id == 0xB0) c.width = v; else c.height = v;
                break;
            }
            case 0xA3: case 0xA1: {                                                                 // SimpleBlock, Block: track number, 16-bit time, flags, one frame
                uint64_t track; n = ebml(p + at, to - at, false, &track);
                if (!n || to - at < (size_t)n + 3 || p[at + (size_t)n + 2] & 0x06) return false;    // laced blocks are not read
                const size_t data = at + (size_t)n + 3;
                [c.packets addObject:[d subdataWithRange:NSMakeRange(data, to - data)]];
                break;
            }
        }
        at = to;
    }
    return true;
}

static NSArray<NSString *> *readSums(NSString *path) {
    NSMutableArray<NSString *> *r = [NSMutableArray array];
    NSString *aom = [NSString stringWithContentsOfFile:[path stringByAppendingString:@".md5"] encoding:NSUTF8StringEncoding error:nil];
    NSString *ff = [NSString stringWithContentsOfFile:[path stringByAppendingString:@".framemd5"] encoding:NSUTF8StringEncoding error:nil];
    for (NSString *line in [(aom ?: ff) componentsSeparatedByString:@"\n"]) {
        if (!line.length || [line hasPrefix:@"#"]) continue;
        NSString *sum = aom ? [line componentsSeparatedByString:@" "].firstObject : [[line componentsSeparatedByString:@","].lastObject stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (sum.length == 32) [r addObject:sum];
    }
    return r;
}

// ---- format descriptions ----

typedef struct { const uint8_t *p; size_t bits, at; } Bits;
static uint32_t get(Bits *b, int n) {
    uint32_t v = 0;
    while (n--) { v = v << 1 | (b->at < b->bits ? b->p[b->at >> 3] >> (7 - (b->at & 7)) & 1u : 0u); b->at++; }
    return v;
}

// vpcC from the first frame header: profile and bit depth. Only 4:2:0 clips are taken, whose level does not matter here.
static NSData *vpcc(NSData *packet, uint32_t *width, uint32_t *height) {
    Bits b = {packet.bytes, packet.length * 8, 0};
    if (get(&b, 2) != 2) return nil;
    uint32_t profile = get(&b, 1); profile |= get(&b, 1) << 1;
    uint8_t depth = 8;
    if (profile & 1 || get(&b, 1)) return nil;       // 4:2:0 only, and a clip does not start with show_existing_frame
    const bool key = !get(&b, 1); get(&b, 2);
    if (key) {
        if (get(&b, 24) != 0x498342) return nil;
        if (profile == 2) depth = get(&b, 1) ? 12 : 10;
        if (get(&b, 3) == 7) return nil;             // RGB
        get(&b, 1); *width = get(&b, 16) + 1; *height = get(&b, 16) + 1;
    } else if (profile) return nil;                  // the depth is not in this frame
    const uint8_t v[] = {1, 0, 0, 0, (uint8_t)profile, 40, (uint8_t)(depth << 4 | 1 << 1), 1, 1, 1, 0, 0};
    return [NSData dataWithBytes:v length:sizeof(v)];
}

static size_t leb128(const uint8_t *p, size_t left, size_t *value) {
    *value = 0;
    for (size_t i = 0; i < 8 && i < left; i++) { *value |= (size_t)(p[i] & 0x7f) << (7 * i); if (!(p[i] & 0x80)) return i + 1; }
    return 0;
}

// The units of a packet without the temporal delimiters, as MP4 stores them. Its first sequence header is copied to *sequence.
static NSData *av1Units(NSData *packet, NSData **sequence) {
    const uint8_t *p = packet.bytes; const size_t n = packet.length; NSMutableData *out = [NSMutableData data];
    for (size_t at = 0; at < n;) {
        const size_t start = at; const uint8_t h = p[at]; const int type = h >> 3 & 15; size_t size;
        at += h & 4 ? 2 : 1;
        if (h & 2) { const size_t l = leb128(p + at, n - at, &size); if (!l) return nil; at += l; } else size = n - at;
        if (at > n || size > n - at) return nil;
        at += size;
        if (type == 1 && !*sequence) *sequence = [packet subdataWithRange:NSMakeRange(start, at - start)];
        if (type != 2) [out appendBytes:p + start length:at - start];
    }
    return out;
}

// av1C from the sequence header (AV1 specification, 5.5.1 and 5.5.2).
static NSData *av1c(NSData *sequence, int *depth, uint32_t *width, uint32_t *height) {
    const uint8_t *p = sequence.bytes; size_t size; const size_t head = p[0] & 4 ? 2 : 1, skip = head + (p[0] & 2 ? leb128(p + head, sequence.length - head, &size) : 0);
    Bits b = {p + skip, (sequence.length - skip) * 8, 0};
    const uint32_t profile = get(&b, 3); get(&b, 1);
    const bool reduced = get(&b, 1); uint32_t level = 0, tier = 0;
    if (reduced) level = get(&b, 5);
    else {
        bool model = false; int delay = 0;
        if (get(&b, 1)) {                                                                           // timing_info
            get(&b, 32); get(&b, 32);
            if (get(&b, 1)) { int zeros = 0; while (zeros < 32 && !get(&b, 1)) zeros++; if (zeros < 32) get(&b, zeros); }
            model = get(&b, 1);
            if (model) { delay = (int)get(&b, 5) + 1; get(&b, 32); get(&b, 10); }
        }
        const bool display = get(&b, 1); const uint32_t points = get(&b, 5) + 1;
        for (uint32_t i = 0; i < points; i++) {
            get(&b, 12);
            const uint32_t l = get(&b, 5), t = l > 7 ? get(&b, 1) : 0;
            if (!i) { level = l; tier = t; }
            if (model && get(&b, 1)) { get(&b, delay); get(&b, delay); get(&b, 1); }
            if (display && get(&b, 1)) get(&b, 4);
        }
    }
    const int w = (int)get(&b, 4) + 1, h = (int)get(&b, 4) + 1; *width = get(&b, w) + 1; *height = get(&b, h) + 1;
    if (!reduced && get(&b, 1)) get(&b, 7);                                                         // frame ids
    get(&b, 3);                                                                                     // 128x128 superblocks, filter_intra, intra_edge_filter
    if (!reduced) {
        get(&b, 4);                                                                                 // interintra, masked compound, warped motion, dual filter
        const bool order = get(&b, 1); if (order) get(&b, 2);
        const bool tools = get(&b, 1) || get(&b, 1);                                                // seq_choose_screen_content_tools, seq_force_screen_content_tools
        if (tools && !get(&b, 1)) get(&b, 1);
        if (order) get(&b, 3);
    }
    get(&b, 3);                                                                                     // superres, cdef, restoration
    const uint32_t high = get(&b, 1), twelve = profile == 2 && high ? get(&b, 1) : 0, mono = profile == 1 ? 0 : get(&b, 1);
    if (profile || mono) return nil;                                                                // only 4:2:0 with chroma
    *depth = high ? 10 : 8;
    const uint8_t v[] = {0x81, (uint8_t)(profile << 5 | level), (uint8_t)(tier << 7 | high << 6 | twelve << 5 | mono << 4 | 0x0c), 0};
    NSMutableData *r = [NSMutableData dataWithBytes:v length:sizeof(v)]; [r appendData:sequence];
    return r;
}

// ---- decoding ----

typedef struct { int frames, errors, dropped; } Counts;
static NSMutableDictionary<NSNumber *, NSString *> *results;       // time stamp -> sum; the callback runs on a thread of the decoder
static NSMutableDictionary<NSNumber *, NSData *> *saved;             // the same for --save
static NSMutableSet<NSString *> *formats;
static Counts counts;

static void hash(CC_MD5_CTX *m, const uint8_t *row, size_t samples, size_t step, bool wide, uint8_t *line, bool change, NSMutableData *copy) {
    if (!wide && step == 1 && !change) { CC_MD5_Update(m, row, (CC_LONG)samples); [copy appendBytes:row length:samples]; return; }
    if (wide) for (size_t x = 0; x < samples; x++) ((uint16_t *)line)[x] = ((const uint16_t *)row)[x * step] >> 6;      // the sample is in the upper ten bits
    else for (size_t x = 0; x < samples; x++) line[x] = row[x * step];
    if (change) line[0] ^= 1;
    CC_MD5_Update(m, line, (CC_LONG)(samples << wide)); [copy appendBytes:line length:samples << wide];
}

static NSString *frameSum(CVPixelBufferRef b, NSMutableData *copy) { // the MD5 of the frame as planar 4:2:0, ten bits in 16-bit little endian
    const OSType f = CVPixelBufferGetPixelFormatType(b);
    const bool wide = f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
    if (!wide && f != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange && f != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) return @"unknown pixel format";
    if (CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly)) return @"no access";
    const size_t w = CVPixelBufferGetWidth(b), h = CVPixelBufferGetHeight(b), y = CVPixelBufferGetBytesPerRowOfPlane(b, 0), c = CVPixelBufferGetBytesPerRowOfPlane(b, 1);
    const uint8_t *py = CVPixelBufferGetBaseAddressOfPlane(b, 0), *pc = CVPixelBufferGetBaseAddressOfPlane(b, 1);
    uint8_t *line = calloc(w + 1, 2); CC_MD5_CTX m; unsigned char d[CC_MD5_DIGEST_LENGTH];
    CC_MD5_Init(&m);
    for (size_t i = 0; i < h; i++) hash(&m, py + i * y, w, 1, wide, line, flip && !i, copy);
    for (size_t k = 0; k < 2; k++) for (size_t i = 0; i < (h + 1) / 2; i++) hash(&m, pc + i * c + (k << wide), (w + 1) / 2, 2, wide, line, false, copy);
    CC_MD5_Final(d, &m);
    free(line); CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    NSMutableString *s = [NSMutableString string]; for (size_t i = 0; i < sizeof(d); i++) [s appendFormat:@"%02x", d[i]];
    return s;
}

static void output(void *ref, void *source, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image, CMTime pts, CMTime duration) {
    (void)ref; (void)source; (void)duration;
    @autoreleasepool {
        NSMutableData *copy = saveTo ? [NSMutableData data] : nil; NSString *sum = image ? frameSum(image, copy) : nil;
        @synchronized(results) {
            if (status) counts.errors++;
            else if (!image || info & kVTDecodeInfo_FrameDropped) counts.dropped++;
            else {
                const OSType f = CVPixelBufferGetPixelFormatType(image);
                counts.frames++; results[@(pts.value)] = sum; if (copy) saved[@(pts.value)] = copy;
                [formats addObject:[NSString stringWithFormat:@"%zux%zu %c%c%c%c", CVPixelBufferGetWidth(image), CVPixelBufferGetHeight(image), f >> 24, f >> 16 & 255, f >> 8 & 255, f & 255]];
            }
        }
    }
}

// Players open a new session when the stream changes: with a new AV1 sequence header, and with a VP9 key frame of another size.
@interface Stream : NSObject
@property NSData *atom; @property uint32_t width, height; @property int depth; @property NSUInteger first;
@end
@implementation Stream
@end

static NSArray<Stream *> *streams(Clip *c, NSMutableArray<NSData *> *packets) {
    NSMutableArray<Stream *> *all = [NSMutableArray array]; NSData *now = nil;
    for (NSData *p in c.packets) {
        Stream *s = [Stream new]; uint32_t w = 0, h = 0; int depth = 8; s.first = packets.count;
        if (c.codec == 'av01') {
            NSData *sequence = nil, *u = av1Units(p, &sequence);
            if (!u) return nil;
            [packets addObject:u];
            if (!sequence || [sequence isEqualToData:now]) continue;
            now = sequence; s.atom = av1c(sequence, &depth, &w, &h);
            if (!s.atom) return nil;
        } else {
            [packets addObject:p]; s.atom = vpcc(p, &w, &h);
            if (!all.count && s.atom && !w) { w = c.width; h = c.height; }                          // a clip that starts with an intra-only frame
            if (!s.atom || !w || (all.count && w == all.lastObject.width && h == all.lastObject.height)) continue;
            depth = ((const uint8_t *)s.atom.bytes)[6] >> 4;
        }
        s.width = w; s.height = h; s.depth = depth; [all addObject:s];
    }
    return all.count && !all[0].first ? all : nil;
}

static OSStatus openSession(Clip *c, Stream *s, CMVideoFormatDescriptionRef *format, VTDecompressionSessionRef *session) {
    NSDictionary *ext = @{(id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{c.codec == 'av01' ? @"av1C" : @"vpcC": s.atom}};
    NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
    NSDictionary *want = @{(id)kCVPixelBufferPixelFormatTypeKey: @(s.depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    const VTDecompressionOutputCallbackRecord callback = {output, NULL};
    const OSStatus st = CMVideoFormatDescriptionCreate(NULL, c.codec, (int32_t)s.width, (int32_t)s.height, (__bridge CFDictionaryRef)ext, format);
    return st ? st : VTDecompressionSessionCreate(NULL, *format, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)want, &callback, session);
}

static void closeSession(CMVideoFormatDescriptionRef *format, VTDecompressionSessionRef *session) {
    if (*session) { VTDecompressionSessionFinishDelayedFrames(*session); VTDecompressionSessionWaitForAsynchronousFrames(*session); VTDecompressionSessionInvalidate(*session); CFRelease(*session); }
    if (*format) CFRelease(*format);
    *session = NULL; *format = NULL;
}

static bool decode(Clip *c, bool quiet) {
    NSMutableArray<NSData *> *packets = [NSMutableArray array]; NSArray<Stream *> *all = streams(c, packets);
    const int depth = all.firstObject.depth; const uint32_t width = all.firstObject.width, height = all.firstObject.height;
    if (!all || depth > 10) { printf("%-44s no 4:2:0 stream of 8 or 10 bits\n", c.name.UTF8String); return false; }
    if (headers) {
        printf("%-44s %s %2d-bit %ux%u, in its header %ux%u, %lu packets, %lu sums, sessions %lu\n", c.name.UTF8String, c.codec == 'av01' ? "AV1" : "VP9", depth, c.width, c.height, width, height,
               (unsigned long)packets.count, (unsigned long)c.sums.count, (unsigned long)all.count);
        return packets.count == c.sums.count;
    }
    CMVideoFormatDescriptionRef format = NULL; VTDecompressionSessionRef session = NULL; CFTypeRef hw = NULL; OSStatus st = 0; NSUInteger next = 0;
    results = [NSMutableDictionary dictionary]; saved = [NSMutableDictionary dictionary]; formats = [NSMutableSet set]; counts = (Counts){0};
    int refused = 0; OSStatus first = 0; const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    for (NSUInteger i = 0; i < packets.count; i++) {
        if (next < all.count && all[next].first == i) {
            closeSession(&format, &session); st = openSession(c, all[next++], &format, &session);
            if (st) { printf("%-44s no session at packet %lu: %d\n", c.name.UTF8String, (unsigned long)i, (int)st); closeSession(&format, &session); if (hw) CFRelease(hw); return false; }
            if (!hw) VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
        }
        NSData *d = packets[i]; CMBlockBufferRef block = NULL; CMSampleBufferRef sample = NULL; const size_t size = d.length;
        const CMSampleTimingInfo time = {CMTimeMake(1, 30), CMTimeMake((int64_t)i, 30), kCMTimeInvalid};
        st = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block);
        if (!st) st = CMBlockBufferReplaceDataBytes(d.bytes, block, 0, size);
        if (!st) st = CMSampleBufferCreateReady(NULL, block, format, 1, 1, &time, 1, &size, &sample);
        if (!st) st = VTDecompressionSessionDecodeFrame(session, sample, async ? kVTDecodeFrame_EnableAsynchronousDecompression : 0, NULL, NULL);
        if (st) { refused++; if (!first) first = st; }
        if (sample) CFRelease(sample); if (block) CFRelease(block);
    }
    closeSession(&format, &session);
    const double s = CFAbsoluteTimeGetCurrent() - t0;
    @synchronized(results) {
        int different = 0, at = -1; NSArray<NSNumber *> *order = [results.allKeys sortedArrayUsingSelector:@selector(compare:)];
        for (NSUInteger i = 0; i < MIN(order.count, c.sums.count); i++) if (![results[order[i]] isEqualToString:c.sums[i]]) { different++; if (at < 0) at = (int)i; }
        if (saveTo) {
            NSMutableData *all = [NSMutableData data]; for (NSNumber *n in order) [all appendData:saved[n]];
            [all writeToFile:[saveTo stringByAppendingPathComponent:[c.name stringByAppendingString:@".yuv"]] atomically:NO];
        }
        const bool ok = c.sums.count && order.count == c.sums.count && !different && !refused && !counts.errors;
        if (!quiet || !ok) {
            printf("%-4s %-44s %s %2d-bit, %3lu of %3lu frames, different %d", ok ? "ok" : "BAD", c.name.UTF8String, c.codec == 'av01' ? "AV1" : "VP9", depth, (unsigned long)order.count, (unsigned long)c.sums.count, different);
            if (at >= 0) printf(" (first %d)", at);
            if (refused || counts.errors || counts.dropped) printf(", refused %d (%d), errors %d, without a picture %d", refused, (int)first, counts.errors, counts.dropped);
            printf(", hardware %s, %.0f ms, %s\n", hw == kCFBooleanTrue ? "yes" : "no", s * 1e3, [[formats.allObjects sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" + "].UTF8String);
        }
        if (hw) CFRelease(hw);
        return ok;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        NSMutableArray<Clip *> *clips = [NSMutableArray array]; double loop = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--headers")) { headers = true; continue; }
            if (!strcmp(argv[i], "--wrong")) { flip = true; continue; }
            if (!strcmp(argv[i], "--async")) { async = true; continue; }
            if (!strcmp(argv[i], "--save") && i + 1 < argc) { saveTo = @(argv[++i]); continue; }
            if (!strcmp(argv[i], "--loop") && i + 1 < argc) { loop = atof(argv[++i]); continue; }
            NSData *d = [NSData dataWithContentsOfFile:@(argv[i])]; Clip *c = [Clip new];
            c.name = @(argv[i]).lastPathComponent; c.packets = [NSMutableArray array]; c.sums = readSums(@(argv[i]));
            if (!d || !(readIvf(c, d) || readMatroska(c, d, 0, d.length)) || !c.codec || !c.packets.count || !c.sums.count) { fprintf(stderr, "%s: cannot be read, or has no sums\n", argv[i]); return 2; }
            [clips addObject:c];
        }
        if (!clips.count) { fprintf(stderr, "usage: vt_vector_test [--async] [--wrong] [--headers] [--loop seconds] [--save directory] clip...\n"); return 2; }
        if (!headers) printf("device: %s\n", MTLCreateSystemDefaultDevice().name.UTF8String);                 // loads the Metal plug-in, which registers the decoder
        int bad = 0, rounds = 0, all = 0; long frames = 0; const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        do {
            for (Clip *c in clips) @autoreleasepool { all++; bad += !decode(c, rounds > 0); frames += counts.frames; if (loop > 0 && CFAbsoluteTimeGetCurrent() - t0 > loop) break; }
            rounds++;
        } while (CFAbsoluteTimeGetCurrent() - t0 < loop);
        printf("%d clips decoded, %ld frames, BAD %d\n", all, frames, bad);
        return bad != 0;
    }
}
