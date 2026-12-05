// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 argument buffers, the encoder side: MTLArgumentEncoder for -newArgumentEncoderWithBufferIndex: of a function and -newArgumentEncoderWithArguments: of the device. The design
// follows the argument buffer work of darrenintr's fork (credited in the README), written again for this plug-in's classes and for the translator's layout reader.
//
// How it works: the system's own encoder refuses a device of tier 1 ("does not identify an argument buffer"), so the plug-in makes its own. The layout comes from the AIR metadata of the
// function (rn_air_argument_layout): the offset of every [[id(n)]] field and its size. A buffer is stored as its 64-bit GPU address (the kernel reads it as a pointer, see the address
// model in the translator), a constant as its bytes. Textures and samplers need the bindless model and are not encoded yet (the slot is zeroed, one log line).
//
// Included from compute.m after rn_mtl3_functable.inc.

static const char rn_argres_key;    // associated to an argument buffer: its textures and samplers per offset and id

@interface RedNaviMTLArgumentEncoder : NSObject {
@public
    id<MTLDevice> dev_;
    rn_air_arg_layout lay_;
    RedNaviMTLBuffer *buf_;              // the argument buffer being encoded
    NSUInteger off_;
    NSString *label_;
}
@end

@implementation RedNaviMTLArgumentEncoder
+ (void)load { Protocol *p = objc_getProtocol("MTLArgumentEncoder"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLArgumentEncoder class]) rn_add_default_resolver(self); }
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)encodedLength { return lay_.length; }
- (NSUInteger)alignment { return lay_.align; }
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset { buf_ = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? buffer : nil; off_ = offset; }
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element {
    [self setArgumentBuffer:buffer offset:start + element * lay_.length];
}
- (const rn_air_arg_field *)fieldWithId:(NSUInteger)index {
    for (unsigned i = 0; i < lay_.nfields; i++) if (lay_.fields[i].id == index) return &lay_.fields[i];
    return NULL;
}
// where element `k` of field `f` sits in the buffer's memory, or NULL when it does not fit
- (uint8_t *)slotOf:(const rn_air_arg_field *)f element:(NSUInteger)k {
    if (!f || !buf_ || !buf_.contents) return NULL;
    const NSUInteger stride = f->count ? f->size / f->count : f->size;
    const NSUInteger at = off_ + f->offset + k * stride;
    if (k >= f->count || at + stride > buf_.length) return NULL;
    return (uint8_t *)buf_.contents + at;
}
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    const rn_air_arg_field *f = [self fieldWithId:index];
    if (!f) { rn_log("argument encoder: no field with id %lu", (unsigned long)index); return; }
    // an array field takes its elements at index, index + 1, ...: the field is the one that starts at or before it
    uint8_t *p = [self slotOf:f element:0];
    if (!p) { rn_log("argument encoder: field %lu does not fit in the argument buffer", (unsigned long)index); return; }
    uint64_t a = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? [(RedNaviMTLBuffer *)buffer gpuAddress] + offset : 0;
    memcpy(p, &a, 8);
}
- (void)setBuffers:(const id __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        const rn_air_arg_field *f = [self fieldWithId:range.location];
        uint8_t *p = [self slotOf:f element:i];
        if (!p) continue;
        id b = buffers ? buffers[i] : nil;
        uint64_t a = [b isKindOfClass:[RedNaviMTLBuffer class]] ? [(RedNaviMTLBuffer *)b gpuAddress] + (offsets ? offsets[i] : 0) : 0;
        memcpy(p, &a, 8);
    }
}
- (void *)constantDataAtIndex:(NSUInteger)index {
    return [self slotOf:[self fieldWithId:index] element:0];
}
// A texture or sampler is a slot number of the bridge's global set 2 (rn_vk_bindless_image_slot), the translator's handle model; the encoder also keeps the object beside the buffer (per offset, by id) so that it lives as long as the buffer's encoding and a
// dispatch that binds the argument buffer names its textures to the bridge. The handle word in the buffer is the slot of the texture or sampler in the bridge's global set.
- (NSMutableDictionary *)resources {
    if (!buf_) return nil;
    NSMutableDictionary *all = objc_getAssociatedObject(buf_, &rn_argres_key);
    if (!all) { all = [NSMutableDictionary new]; objc_setAssociatedObject(buf_, &rn_argres_key, all, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
    NSNumber *o = @(off_);
    NSMutableDictionary *mine = all[o];
    if (!mine) { mine = [NSMutableDictionary new]; all[o] = mine; }
    return mine;
}
- (void)setTexture:(id)texture atIndex:(NSUInteger)index {
    uint8_t *p = [self slotOf:[self fieldWithId:index] element:0];
    if (p) { uint64_t h = [texture isKindOfClass:[RedNaviMTLTexture class]] && ((RedNaviMTLTexture *)texture)->img ? rn_vk_bindless_image_slot(rn_vk_shared(), ((RedNaviMTLTexture *)texture)->img) : 0; memcpy(p, &h, 8); }
    @synchronized (buf_) { if (texture) [self resources][@(index)] = texture; else [[self resources] removeObjectForKey:@(index)]; }
}
- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index {
    uint8_t *p = [self slotOf:[self fieldWithId:index] element:0];
    if (p) { uint64_t h = [sampler isKindOfClass:[RedNaviMTLSamplerState class]] ? rn_vk_bindless_sampler_slot(rn_vk_shared(), ((RedNaviMTLSamplerState *)sampler)->s) : 0; memcpy(p, &h, 8); }
    @synchronized (buf_) { if (sampler) [self resources][@(index)] = sampler; else [[self resources] removeObjectForKey:@(index)]; }
}
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index { (void)index; rn_log("argument encoder: nested argument buffers are not supported yet"); return nil; }
@end

// The encoder for the argument buffer at [[buffer(bufferIndex)]] of a function (ours or the system's).
static id rn_new_argument_encoder(id fobj, id<MTLDevice> dev, NSUInteger bufferIndex) {
    RedNaviMTLFunction *f = [fobj isKindOfClass:[RedNaviMTLFunction class]] ? fobj : rn_source_function(fobj, dev);
    if (!f || !f->bitcode.length) { rn_log("newArgumentEncoderWithBufferIndex: no bitcode for the function"); return nil; }
    RedNaviMTLArgumentEncoder *e = [RedNaviMTLArgumentEncoder new];
    char err[256] = "";
    if (rn_air_argument_layout(NULL, f->bitcode.bytes, f->bitcode.length, f->name.UTF8String, (uint32_t)bufferIndex, &e->lay_, err, sizeof err)) {
        rn_log("newArgumentEncoderWithBufferIndex:%lu of %s: %s", (unsigned long)bufferIndex, f->name.UTF8String, err);
        return nil;
    }
    e->dev_ = dev;
    return e;
}

// The system's function class answers -newArgumentEncoderWithBufferIndex: itself and asserts on this device: the plug-in answers first. The function does not know its device, so the
// first device the plug-in made stands in (there is one card).
static id<MTLDevice> rn_argenc_device(void) { static id<MTLDevice> d; if (!d) d = MTLCreateSystemDefaultDevice(); return d; }
static void rn_install_argument_encoder_hooks(void) {
    const char *names[] = {"_MTLFunctionInternal", "RedNaviMTLFunction"};
    for (unsigned i = 0; i < 2; i++) {
        Class c = objc_getClass(names[i]);
        if (!c) continue;
        SEL s1 = sel_registerName("newArgumentEncoderWithBufferIndex:");
        SEL s2 = sel_registerName("newArgumentEncoderWithBufferIndex:reflection:");
        // new... methods return an owned object: the blocks hand over a retained one
        IMP i1 = imp_implementationWithBlock(^uintptr_t(id self, NSUInteger index) { return (uintptr_t)CFBridgingRetain(rn_new_argument_encoder(self, rn_argenc_device(), index)); });
        IMP i2 = imp_implementationWithBlock(^uintptr_t(id self, NSUInteger index, id *reflection) { if (reflection) *reflection = nil; return (uintptr_t)CFBridgingRetain(rn_new_argument_encoder(self, rn_argenc_device(), index)); });
        if (!class_addMethod(c, s1, i1, "@24@0:8Q16")) method_setImplementation(class_getInstanceMethod(c, s1), i1);
        if (!class_addMethod(c, s2, i2, "@32@0:8Q16^@24")) method_setImplementation(class_getInstanceMethod(c, s2), i2);
        rn_log("argument encoder hooks installed on %s", names[i]);
    }
}

// The textures the argument buffers of a dispatch point to are named to the bridge, which makes them current on the card before the dispatch (the shader reaches them through the global
// set of images, not through a binding of its own).
static void rn_use_argument_buffer_textures(RNDispatch *d) {
    for (unsigned j = 0; j < RN_MTL_SLOTS; j++) {
        RedNaviMTLBuffer *b = d->bufs[j];
        if (!b) continue;
        NSDictionary *mine = nil;
        @synchronized (b) { mine = [[objc_getAssociatedObject(b, &rn_argres_key) objectForKey:@(d->offs[j])] copy]; }
        for (id r in mine.allValues) if ([r isKindOfClass:[RedNaviMTLTexture class]] && ((RedNaviMTLTexture *)r)->img) rn_vk_bindless_use_image(((RedNaviMTLTexture *)r)->img);
    }
}
