// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Shared textures: newSharedTextureWithDescriptor:, -newSharedTextureHandle and newSharedTextureWithHandle:. A shared texture is a texture over an IOSurface made for it; its handle is a
// small object that carries the surface (and what is needed to rebuild the texture) through XPC to another process, which opens it with newSharedTextureWithHandle:. The surface is the
// only thing the two processes share, the same way every other IOSurface texture of this plug-in works (the texture syncs its image from the surface and back). Written for this plug-in
// from the Metal API description; darrenintr's fork has the same feature (credited in the README).

#import <IOSurface/IOSurfaceObjC.h>

static uint32_t rn_shared_fourcc(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: return 'BGRA';
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: return 'RGBA';
    case MTLPixelFormatRGBA16Float: return 'RGhA';
    case MTLPixelFormatRGB10A2Unorm: return 'R10k';
    case MTLPixelFormatBGR10A2Unorm: return 'l10r';
    case MTLPixelFormatR8Unorm: return 'L008';
    case MTLPixelFormatRG8Unorm: return '2C08';
    case MTLPixelFormatR16Unorm: return 'L016';
    case MTLPixelFormatRG16Unorm: return '2C16';
    case MTLPixelFormatR16Float: return 'L00h';
    case MTLPixelFormatRG16Float: return '2C0h';
    case MTLPixelFormatR32Float: return 'L00f';
    default: return 0;
    }
}

@interface RedNaviMTLSharedTextureHandle : MTLSharedTextureHandle <NSSecureCoding> {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    IOSurfaceRef surf_;
    uint64_t registryID_;
    MTLPixelFormat pf_;
    NSUInteger w_, h_;
    MTLTextureUsage usage_;
}
@end

@implementation RedNaviMTLSharedTextureHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (void)dealloc { if (surf_) CFRelease(surf_); }
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (void)encodeWithCoder:(NSCoder *)c {
    if (![c isKindOfClass:[NSXPCCoder class]] || !surf_) { [c failWithError:[NSError errorWithDomain:NSCocoaErrorDomain code:NSCoderInvalidValueError userInfo:nil]]; return; }
    [c encodeObject:(__bridge IOSurface *)surf_ forKey:@"rn_surface"];
    [c encodeInt64:(int64_t)registryID_ forKey:@"rn_registry"];
    [c encodeInteger:(NSInteger)pf_ forKey:@"rn_pf"];
    [c encodeInteger:(NSInteger)w_ forKey:@"rn_w"];
    [c encodeInteger:(NSInteger)h_ forKey:@"rn_h"];
    [c encodeInteger:(NSInteger)usage_ forKey:@"rn_usage"];
    if (label_) [c encodeObject:label_ forKey:@"rn_label"];
}
- (instancetype)initWithCoder:(NSCoder *)c {
    if (![c isKindOfClass:[NSXPCCoder class]] || !(self = [super init])) return nil;
    IOSurface *s = [c decodeObjectOfClass:[IOSurface class] forKey:@"rn_surface"];
    if (!s) return nil;
    surf_ = (IOSurfaceRef)CFBridgingRetain(s);
    registryID_ = (uint64_t)[c decodeInt64ForKey:@"rn_registry"];
    pf_ = (MTLPixelFormat)[c decodeIntegerForKey:@"rn_pf"];
    w_ = (NSUInteger)[c decodeIntegerForKey:@"rn_w"];
    h_ = (NSUInteger)[c decodeIntegerForKey:@"rn_h"];
    usage_ = (MTLTextureUsage)[c decodeIntegerForKey:@"rn_usage"];
    label_ = [c decodeObjectOfClass:[NSString class] forKey:@"rn_label"];
    return self;
}
@end

static RedNaviMTLTexture *rn_new_shared_texture(id<MTLDevice> dev, MTLTextureDescriptor *desc) {
    if (!desc || desc.textureType != MTLTextureType2D || desc.sampleCount != 1 || desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || !desc.width || !desc.height ||
        desc.storageMode == MTLStorageModeMemoryless || desc.storageMode == MTLStorageModePrivate) { rn_log("newSharedTexture: needs a single-sample 2D texture of one level in Shared or Managed storage"); return nil; }
    const int fmt = rn_vk_format_of(desc.pixelFormat);
    const unsigned bpp = fmt ? rn_vk_format_texel_bytes(fmt) : 0;
    if (!bpp || !rn_shared_fourcc(desc.pixelFormat)) { rn_log("newSharedTexture: pixel format %lu is not supported", (unsigned long)desc.pixelFormat); return nil; }
    const size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)desc.width * bpp);
    NSMutableDictionary *p = [@{(id)kIOSurfaceWidth: @(desc.width), (id)kIOSurfaceHeight: @(desc.height), (id)kIOSurfaceBytesPerElement: @(bpp),
                                (id)kIOSurfaceBytesPerRow: @(bpr), (id)kIOSurfaceAllocSize: @(bpr * desc.height)} mutableCopy];
    if (rn_shared_fourcc(desc.pixelFormat)) p[(id)kIOSurfacePixelFormat] = @(rn_shared_fourcc(desc.pixelFormat));
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)p);
    if (!io) { rn_log("newSharedTexture: IOSurfaceCreate failed"); return nil; }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc iosurface:io plane:0];
    CFRelease(io);
    if (t) t->shareable_ = YES;
    return t;
}

static RedNaviMTLTexture *rn_new_texture_from_shared_handle(id<MTLDevice> dev, id handle) {
    if (![handle isKindOfClass:[RedNaviMTLSharedTextureHandle class]]) return nil;
    RedNaviMTLSharedTextureHandle *h = handle;
    if (!h->surf_ || (h->dev_ && h->dev_ != dev) || (!h->dev_ && h->registryID_ != dev.registryID)) return nil;
    if (h->w_ != IOSurfaceGetWidth(h->surf_) || h->h_ != IOSurfaceGetHeight(h->surf_) || IOSurfaceGetPlaneCount(h->surf_)) return nil;
    const int fmt = rn_vk_format_of(h->pf_);
    if (!fmt || rn_vk_format_texel_bytes(fmt) != IOSurfaceGetBytesPerElement(h->surf_)) return nil;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:h->pf_ width:h->w_ height:h->h_ mipmapped:NO];
    d.usage = h->usage_;
    d.storageMode = MTLStorageModeShared;
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:d iosurface:h->surf_ plane:0];
    if (t) { t->shareable_ = YES; if (h->label_) t->label_ = [h->label_ copy]; }
    return t;
}

static MTLSharedTextureHandle *rn_shared_texture_handle_of(RedNaviMTLTexture *t) {
    if (!t->shareable_ || !t->surf) return nil;
    RedNaviMTLSharedTextureHandle *h = [RedNaviMTLSharedTextureHandle new];
    h->dev_ = t->dev; h->surf_ = (IOSurfaceRef)CFRetain(t->surf); h->registryID_ = t->dev.registryID;
    h->pf_ = t->pf; h->w_ = t->w; h->h_ = t->h; h->usage_ = t->usage_; h->label_ = [t->label_ copy];
    return h;
}
