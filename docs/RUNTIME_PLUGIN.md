# The runtime plug-in: what works and what does not

The Metal plug-in in `RedNaviMTL/rt/` (GPL-3.0-only) runs on `rn-m2rt` in the translator repository, which wraps steelbrain's metal2vulkan runtime. It is meant to replace the old plug-in (`RedNaviMTL/compute.m` and `librn_air2spirv.dylib`) for every application. This file is the inventory of what is still in the way. Keep it current: a part is "works" only after a run on hardware.

`tools/rt_features_test.m` produces most of the table below. Each part runs in a process of its own and checks values, so one crash is one line.

## Inventory

Measured on the RX 7800 XT on 2026-12-26, old plug-in against the runtime plug-in of 13091bb9, both on the same machine and macOS 26.7.3.

| Part | Old plug-in | Runtime plug-in |
|---|---|---|
| Compute, render, textures, samplers, heaps, fences, events | works | works (`rt_compute_test`, `rt_texture_test`, `rt_render_test`) |
| IOSurface textures, presentation, Core Animation, WindowServer | works | works; WindowServer runs on it on the test desktop |
| Argument buffers written by hand (`gpuAddress`, `gpuResourceID`) | works | works |
| Argument encoder from a function | works | works |
| Argument encoder from `MTLArgumentDescriptor`s | crashes | works |
| Visible function tables, compute and render | compute only | works (also `function_table_test`) |
| Libraries compiled from source, with function constants | works | works: the plug-in reads the metallib out of Metal's library and makes its own library of it |
| Linked functions | works | works (also `linked_function_test`); `MTLLinkedFunctions.groups` is not passed on |
| Intersection function tables | not offered | not offered: no ray tracing |
| Stitched functions | fails in this test | works: Metal's own compiler service writes them, from its twins of the functions |
| CoreImage | works | works: 17 filter chains give the old plug-in's pixel (`ci_test`) |
| MetalPerformanceShaders | works | works for the kernels tried |
| Dynamic libraries | missing | missing |
| Binary archives | refused | refused |
| Indirect command buffers, compute | works | works for commands the CPU encodes (`icb_test`) |
| Indirect command buffers, render | missing | works for commands the CPU encodes; a shader cannot encode them |
| Depth bounds | missing | refused |
| Vertex amplification above 1 | missing | refused |
| Mesh and object shaders | refused at pipeline creation | refused at pipeline creation: with `RN_RT_MESH=1` the pipeline is made and the first draw loses the device (the submission is rejected with -22; the cause is not found) |
| Residency sets | works | works |
| Metal IO queues | works | works (Metal's own, over the plug-in) |
| `recommendedMaxWorkingSetSize`, `currentAllocatedSize` | works | works: VRAM less 1 GB (13648330752 on the 7800 XT, same as the old one); buffers, textures and heaps are counted |
| Counters and timestamps | missing | missing |
| Sparse resources | a heap is made; nothing sparse was checked | refused |
| Ray tracing | not offered | not offered |
| Metal 4 | missing | missing |
| MSAA | works | works |
| Pixel formats | lacks 11, 31, 40 to 43, 93, 130 to 135, 140 to 143, 150 to 153, 240, 241, 261 | lacks only 255 (Depth24Unorm_Stencil8, which this hardware does not have) |
| OpenGL (AppleMetalOpenGLRenderer over the plug-in) | works, see `OPENGL_PLAN.md` | not tried; `newFunctionWithGLCoreIR:` is missing |
| VCN video decoding | works | not tried |

Selectors the runtime plug-in logged as not implemented during these runs: `protectionOptions` (command buffer, heap), `setGPUPriority:` and `setBackgroundGPUPriority:` (queue), `globalTraceObjectID` (compute encoder), `bitCodeFileSize`, `bitCodeOffset` and `libraryData` (function), `externFunctionNames` (library), `isDrawable` and `length` (texture).

## Known from reading the code, not yet tried

- A texture over an IOSurface that a shader reaches only through an argument buffer, without `useResource:`, is neither loaded from nor written back to the surface. Residency sets do not change that.
- A library that stays Metal's own (a dynamic one) has its functions converted one by one, and their constant values are lost (`rn_own_function`). `functionConstantsDictionary` of the plug-in's functions is empty.
- `newArgumentEncoderWithBufferBinding:` and the encoder reflection of `newArgumentEncoderWithBufferIndex:reflection:` are not there (the latter answers nil).
- An indirect command buffer is replayed by the CPU as it is executed (`rt/icb.m`): a range or a command that the GPU writes earlier in the same command buffer is not seen.
- Parts upstream's runtime does not have (`docs/METAL-COVERAGE.md` at the pin): argument encoders, stitching, sparse resources, depth bounds, vertex amplification, Metal 4, IO queues, ray tracing, tile shaders. Binary archives are the consumer's job.
