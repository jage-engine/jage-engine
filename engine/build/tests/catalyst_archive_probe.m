// catalyst_archive_probe <store|load> <file>: stores one render pipeline in a Metal binary archive, or makes it from the stored archive alone.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) {
            printf("no Metal device\n");
            return 2;
        }
        NSError* error = nil;
        NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\nstruct In { float4 position [[attribute(0)]]; };\n"
                            "struct Out { float4 position [[position]]; float2 uv; };\n"
                            "vertex Out vs(In in [[stage_in]]) { Out out; out.position = in.position; out.uv = in.position.xy; return out; }\n"
                            "fragment float4 fs(Out in [[stage_in]]) { return float4(in.uv, 0, 1); }\n";
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (library == nil) {
            printf("the probe's shader does not compile: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        MTLRenderPipelineDescriptor* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [library newFunctionWithName:@"vs"];
        pipeline.fragmentFunction = [library newFunctionWithName:@"fs"];
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        MTLVertexDescriptor* vertices = [MTLVertexDescriptor new];
        vertices.attributes[0].format = MTLVertexFormatFloat4;
        vertices.attributes[0].bufferIndex = 30;
        vertices.layouts[30].stride = 16;
        pipeline.vertexDescriptor = vertices;
        NSURL* file = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]];
        MTLBinaryArchiveDescriptor* descriptor = [MTLBinaryArchiveDescriptor new];
        if (strcmp(argv[1], "store") == 0) {
            id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
            if (archive == nil || ![archive addRenderPipelineFunctionsWithDescriptor:pipeline error:&error] || ![archive serializeToURL:file error:&error]) {
                printf("not stored: %s\n", error.localizedDescription.UTF8String);
                return 1;
            }
            printf("stored\n");
            return 0;
        }
        descriptor.url = file;
        id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
        if (archive == nil) {
            printf("not loaded: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        pipeline.binaryArchives = @[ archive ];
        if ([device newRenderPipelineStateWithDescriptor:pipeline options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&error] == nil) {
            printf("not served: %s\n", [error.localizedDescription componentsSeparatedByString:@"\n"].firstObject.UTF8String);
            return 1;
        }
        printf("served\n");
        return 0;
    }
}
