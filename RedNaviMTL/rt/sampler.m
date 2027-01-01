// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"

@implementation RedNaviMTLSamplerState {
    id<MTLDevice> dev;
    NSString *name;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLSamplerDescriptor *)x {
    if (!(self = [super init])) return nil;
    dev = d; name = [x.label copy];
    // lodBias and reductionMode are newer than the SDKs this builds with may declare: they are read where the descriptor has them.
    float bias = 0;
    NSUInteger reduction = 0;
    if ([x respondsToSelector:sel_registerName("lodBias")]) bias = [[(id)x valueForKey:@"lodBias"] floatValue];
    if ([x respondsToSelector:sel_registerName("reductionMode")]) reduction = [[(id)x valueForKey:@"reductionMode"] unsignedIntegerValue];
    const rn_rt_sampler_desc c = {(uint32_t)x.minFilter, (uint32_t)x.magFilter, (uint32_t)x.mipFilter, (uint32_t)x.sAddressMode, (uint32_t)x.tAddressMode, (uint32_t)x.rAddressMode,
        (uint32_t)x.borderColor, x.normalizedCoordinates, x.lodAverage, rn_u32(x.maxAnisotropy), (uint32_t)x.compareFunction, rn_u32(reduction), x.lodMinClamp, x.lodMaxClamp, bias};
    s = rn_rt_sampler_new(rn_rt(), &c);
    if (!s) rn_log("sampler state: %s", rn_rt_error());
    return s ? self : nil;
}
- (void)dealloc { rn_rt_sampler_free(s); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return name; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = rn_rt_sampler_gpu_resource_id(s); return r; }
@end

void rn_sampler_install(Class k, Class sup) {
    rn_make(k, sup, "newSamplerStateWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, MTLSamplerDescriptor *d) { return GIVE([[RedNaviMTLSamplerState alloc] initWithDevice:self descriptor:d]); });
}
