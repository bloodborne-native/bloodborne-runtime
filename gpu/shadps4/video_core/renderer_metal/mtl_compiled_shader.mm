// SPDX-License-Identifier: GPL-2.0-or-later
// From Wooloomooloo2/bloodborne_mac_port (0b50589, GPL-2.0-or-later), adapted to bloodborne-runtime.
// bbport: CompiledShader's out-of-line members (mtl_shader.h), in the Metal-native core so that
// core code (mtl_draw_core.mm) and its unit tests can hold CompiledShaders without the SPIR-V
// compiler.
#import <Metal/Metal.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <utility>
#include "video_core/renderer_metal/mtl_shader.h"

namespace Metal {

CompiledShader::~CompiledShader() {
    // Balance the +1 of __bridge_retained; ARC releases at the end of the scope.
    if (function) {
        id<MTLFunction> released = (__bridge_transfer id<MTLFunction>)function;
        (void)released;
    }
    if (library) {
        id<MTLLibrary> released = (__bridge_transfer id<MTLLibrary>)library;
        (void)released;
    }
}

void* CompiledShader::FunctionFor(const std::array<u32, 2>& mrt_order) const {
    if (!mrt_constants || !library ||
        (mrt_order[0] == 0xe4e4e4e4u && mrt_order[1] == 0xe4e4e4e4u)) {
        return function;
    }
    // Per library: shaders with the same text share one (SharedLibrary), and the binary archive
    // must see each function once. Kept for the process, as the libraries are.
    static std::mutex mutex;
    static std::map<std::pair<const void*, u64>, void*> functions;
    const u64 order = u64(mrt_order[0]) | (u64(mrt_order[1]) << 32);
    std::lock_guard lock{mutex};
    void*& made = functions[{library, order}];
    if (!made) {
        @autoreleasepool {
            MTLFunctionConstantValues* values = [MTLFunctionConstantValues new];
            [values setConstantValue:&mrt_order[0] type:MTLDataTypeUInt atIndex:kMrtOrderConstant];
            [values setConstantValue:&mrt_order[1] type:MTLDataTypeUInt
                             atIndex:kMrtOrderConstant + 1];
            NSError* error = nil;
            id<MTLFunction> specialized =
                [(__bridge id<MTLLibrary>)library newFunctionWithName:[NSString stringWithUTF8String:entry.c_str()]
                                                       constantValues:values
                                                                error:&error];
            if (!specialized) {
                // Never expected; the function in order draws, its swizzled colours wrong.
                std::printf("Metal: %s for channel order %08x %08x: %s\n", entry.c_str(),
                            mrt_order[0], mrt_order[1],
                            error ? error.localizedDescription.UTF8String : "unknown error");
                return function;
            }
            made = (__bridge_retained void*)specialized;
        }
    }
    return made;
}

const ShaderBinding* CompiledShader::Find(u32 set, u32 binding, ShaderBinding::Kind kind) const {
    for (const ShaderBinding& b : bindings) {
        if (b.set == set && b.binding == binding && b.kind == kind) {
            return &b;
        }
    }
    return nullptr;
}

} // namespace Metal
