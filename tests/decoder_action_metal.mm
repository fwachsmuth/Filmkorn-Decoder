// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#import <Metal/Metal.h>
#include <cstring>
#include <functional>
#include <stdexcept>

void metalActionPixels(const void* input,void* output,size_t bytes,
                       const std::function<void(void*,void*,void*)>& action) {
    @autoreleasepool {
        static id<MTLDevice> device=MTLCreateSystemDefaultDevice();
        static id<MTLCommandQueue> queue=[device newCommandQueue];
        id<MTLBuffer> src=[device newBufferWithBytes:input length:bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst=[device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!queue || !src || !dst) throw std::runtime_error("Physical Metal action fixture unavailable");
        memset(dst.contents,0x55,bytes);
        action((__bridge void*)src,(__bridge void*)dst,(__bridge void*)queue);
        memcpy(output,dst.contents,bytes);
    }
}
