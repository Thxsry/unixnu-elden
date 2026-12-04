/* SPDX-License-Identifier: MIT */
/* C ABI of the bridge's Metal objects (NativeMetalObjects.rs): the metal2vulkan runtime's device, resources, states, queues, command buffers
 * and encoders as opaque handles, for the Objective-C frontend (NativeBridgeMetalFrontend.mm). Enumerations and option words are Metal's raw
 * values. A call that fails returns 0/NULL and leaves its reason in nmb_last_error() (per thread). Every handle is released once with its
 * release call; an encoder is released by its end call (or by nmb_encoder_discard when it is never ended). */
#ifndef NATIVE_METAL_OBJECTS_H
#define NATIVE_METAL_OBJECTS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct NmbDevice NmbDevice;
typedef struct NmbBuffer NmbBuffer;
typedef struct NmbHeap NmbHeap;
typedef struct NmbTexture NmbTexture;
typedef struct NmbLibrary NmbLibrary;
typedef struct NmbDynamicLibrary NmbDynamicLibrary;
typedef struct NmbFunction NmbFunction;
typedef struct NmbFunctionHandle NmbFunctionHandle;
typedef struct NmbVisibleFunctionTable NmbVisibleFunctionTable;
typedef struct NmbRateMap NmbRateMap;
typedef struct NmbComputePipeline NmbComputePipeline;
typedef struct NmbRenderPipeline NmbRenderPipeline;
typedef struct NmbSampler NmbSampler;
typedef struct NmbDepthStencil NmbDepthStencil;
typedef struct NmbQueue NmbQueue;
typedef struct NmbCommandBuffer NmbCommandBuffer;
typedef struct NmbEncoder NmbEncoder;
typedef struct NmbEvent NmbEvent;
typedef struct NmbFence NmbFence;

const char *nmb_last_error(void);
/* The bridge's embedded AIR fixtures: the runtime's own runtime_examples and kernel_function_constant_gate_fold. */
const void *nmb_fixture_air(size_t *length);
// The GPU scanout's half-float conversion kernel as AIR bitcode (GpuScanoutPresenter.h).
const void *nmb_scanout_convert_air(size_t *length);
const void *nmb_function_constant_air(size_t *length);

/* Captured CoreAnimation real-time/fixed scheduling parameters propagated to compositor runtime workers (PR #84). */
struct NmbCompositorSchedPolicy {
    uint32_t valid;
    int32_t pthread_policy;
    int32_t pthread_priority;
    uint32_t has_time_constraint;
    uint32_t period;
    uint32_t computation;
    uint32_t constraint;
    uint32_t preemptible;
    uint32_t has_extended;
    uint32_t timeshare;
    uint32_t has_precedence;
    int32_t importance;
};
void nmb_set_compositor_sched_policy(const struct NmbCompositorSchedPolicy *policy);

/* loader: a library exporting vkGetInstanceProcAddr (Turnip on the tablet). cache: a writable directory for translated shaders. */
NmbDevice *nmb_device_open(const char *loader, const char *cache);
void nmb_device_release(NmbDevice *);
size_t nmb_device_name(const NmbDevice *, char *out, size_t size);
uint64_t nmb_device_max_buffer_length(const NmbDevice *);
// Pipeline makings (count, total us, longest us, waited us, failed), sink messages (info, warning+), shader cache hits/misses/writes.
bool nmb_device_work_stats(const NmbDevice *, uint64_t out[10]);
/* The shader cache's full counts in 24 words: hits, misses, function hits and misses, driver data found and unchanged, render pipeline hits and misses,
 * rejected, read failures, writes, writes queued, writes on a calling thread, bytes written, queued hits, write failures, evictions, driver cache loads,
 * driver pipeline hits, driver pipeline misses, driver saves, truncated driver data, mismatched driver data, then one spare zero. */
bool nmb_device_shader_cache_detail(const NmbDevice *, uint64_t out[24]);
/* The read-only system cache layer of the device opened after this call: the directory at root, read only where it, every directory
 * on the way to an entry and the entry are owned by one of the count user ids and not writable by group or others, never through a
 * link. A device asks its own cache directory first and the layer for what that lacks. False with nmb_last_error where the directory
 * fails the test (no layer then); a null root names none. */
bool nmb_system_cache_open(const char *root, const uint32_t *owners, size_t count);
/* The cache directory of the device opened after this call makes its directories and entries readable by everyone (0755, 0644):
 * the process that fills the system layer through its own directory. */
void nmb_cache_readable_by_all(bool on);
/* Entries read from the system layer and accepted, entries whose contents were refused, levels refused for kind, owner or mode,
 * bytes of the accepted entries. False without a layer. */
bool nmb_system_cache_counts(uint64_t out[4]);
/* A file under the system layer by the layer's rules, at most limit bytes: a malloc block the caller frees, or null. The caller
 * checks the contents and reports its verdict. */
uint8_t *nmb_system_cache_read(const char *relative, uint64_t limit, size_t *length);
void nmb_system_cache_verdict(bool accepted, uint64_t bytes);
/* The translator source the runtime was built from, which keys the shader cache (build-native-metal-bridge.py). */
const char *nmb_runtime_build(void);
void nmb_set_suppress_pipeline_records(bool suppress);
// Linear images made/refused/refused again, shadowed textures, shadow copies, texels copied back, linear passes in place/through copies.
bool nmb_device_texture_counts(const NmbDevice *, uint64_t out[8]);
// Extended shadow diagnostics: refused rows, refused placement, exact shadows, lazy unmade/made, attachment passes, standing skipped/checked.
bool nmb_device_texture_counts_ext(const NmbDevice *, uint64_t out[8]);
// Rotated pass-run & host-image placement diagnostics: seen, joined, continued, compute passed/ended, reject mask, placed fail align/size.
bool nmb_device_pass_run_counts(uint64_t out[17]);
bool nmb_device_pass_run_cause_counts(uint64_t out[12]);
bool nmb_device_pta_crop_stats(uint64_t out[6]);
void nmb_set_encoder_times_hook(void (*hook)(const char *));
// Records warmed, failed and unread, driver bytes the warm pass added; scheduler passes and batches submitted on the committing thread;
// render log waits, and encoder ends the lowering thread lowered.
bool nmb_device_flow_counts(const NmbDevice *, uint64_t out[8]);
// Grouped submissions/batches, command pools made/reused, linear passes in place/through copies, region pipelines evicted;
// commit calls and microseconds in total/lowering/recording/pipeline wait/lock wait/scheduler pass/submission.
bool nmb_device_fast_path_counts(const NmbDevice *, uint64_t out[15]);
// Passes begun as instances, split inline; instance splits for a barrier, tile memory, a memoryless write, a pending pipeline; stand-ins
// made and their bytes; stand-in copies made and those made at draws.
bool nmb_device_pass_counts(const NmbDevice *, uint64_t out[10]);
// Memoryless colors' backings: pooled made, taken, taken in flight, kept made; passes opened inline, not opened inline for a memoryless
// color and for a memoryless write at their first draw; instance splits at a later memoryless write.
bool nmb_device_backing_counts(const NmbDevice *, uint64_t out[8]);
// Bytes of pooled blocks live and placed in them, empty kept, dedicated, host imports; bytes allocated so far; pooled and dedicated
// blocks live; GPU pool blocks made and released.
bool nmb_device_memory_counts(const NmbDevice *, uint64_t out[10]);
bool nmb_heap_set_pool_stats(uint64_t out[3]);
// Live blocks of the runtime's own device memory: seven size classes each (at most 16, 32, 40, 48, 56, 64 MiB,
// larger) of pooled blocks with a placement [0], pooled blocks kept empty [7], spare image blocks [14], dedicated blocks of an image
// [21] and of a buffer [28]; bytes of the spare blocks [35] and of the dedicated blocks of images [36] and buffers [37]; lazily
// allocated blocks with a placement [38] and kept without one [42], each as blocks, bytes, blocks the driver committed, bytes it
// committed; buffers' own imported pages as blocks and bytes [46].
bool nmb_device_memory_kinds(const NmbDevice *, uint64_t out[48]);
// VkPipelines the pipeline states' variants made, of them made at a state's creation and how many of those a draw or dispatch took,
// those made at a draw or dispatch by a host step; nanoseconds inside the driver's graphics and compute pipeline makings; functions
// translated and shader modules made.
bool nmb_device_pipeline_counts(const NmbDevice *, uint64_t out[8]);
/* The runtime's command buffer stages from sequence from on (bridge patch 0022): 24-byte records {u64 uptime ns, u64 id, u32 sequence,
 * u16 stage, u16 arg}; returns how many, *next the sequence to ask for next. */
size_t nmb_stage_ring_read(uint64_t from, void *out, size_t max, uint64_t *next);
/* Frees the runtime's spare dedicated blocks and kept empty pooled blocks (memory pressure); returns how many went. */
size_t nmb_device_release_kept_memory(const NmbDevice *);
/* Purgeable memory (NativeMetalPurge.rs). A buffer or texture the device made of its own memory, or a heap, whose state is Volatile or
 * Empty is discarded while nothing uses it: no command buffer that named it is recording or in flight (the holds below), nothing made
 * of it lives (a view, a texture over it, a resource placed in it), neither its CPU pointer nor its GPU address was handed out, and no
 * call is inside it. Its handle stays valid: NonVolatile places it again and answers Empty, and any other use of it places it again
 * with zeroed memory. NATIVE_METAL_PURGE=0 in the environment when the device opens discards nothing.
 * nmb_device_purge: cause 0 (memory pressure) discards every such resource, cause 1 (age) those idle for idle_ms; the bytes discarded.
 * nmb_device_purge_pending: the resources a later call may still discard. nmb_purge_age_ms: the age to pass (the runtime's spare
 * block age). nmb_device_purge_counts, sixteen words: resources and bytes discarded by pressure, then by age; resources and bytes
 * placed again by a NonVolatile request, then by another use; Empty answers for discarded contents; bytes discarded now; bytes that
 * became Volatile or Empty so far and those of them never discardable (pointer or address handed out); the bytes the last call left
 * because they were in use, tied to what was made of them, or not idle long enough; placements again that failed. */
uint64_t nmb_device_purge(const NmbDevice *, uint32_t cause, uint64_t idle_ms);
uint64_t nmb_device_purge_pending(const NmbDevice *);
uint64_t nmb_purge_age_ms(void);
bool nmb_device_purge_counts(const NmbDevice *, uint64_t out[16]);
// Call stacks that allocated device memory of 4 MiB or more, most bytes first: records of twelve words (bytes, allocations, ten return
// addresses); returns how many were written, at most max.
size_t nmb_allocation_sites(uint64_t *out, size_t max);
// No-copy ranges checked, and those whose pages had changed since a buffer was last made over them (reported to the runtime as remapped).
bool nmb_no_copy_remaps(uint64_t out[2]);
/* Artifact lookups and driver pipeline records are separate cache layers. */
struct NmbShaderCacheStats {
    uint64_t hits, misses, rejected, read_failures, writes, write_failures, evictions;
    uint64_t driver_loads, driver_hits, driver_misses, driver_saves, driver_truncated, driver_mismatched, driver_unchanged;
};
bool nmb_device_shader_cache_stats(const NmbDevice *, struct NmbShaderCacheStats *);
size_t nmb_last_warning(char *out, size_t size);
size_t nmb_warning_summary(char *out, size_t size);
bool nmb_device_max_threads_per_threadgroup(const NmbDevice *, uint64_t out[3]);
/* Device queries the runtime answers by Metal selector: Apple's private counts and flags where the device has an answer of its own,
 * and the public queries. A selector's kind says its result and argument. */
enum {NMB_ANSWER_COUNT = 0, NMB_ANSWER_FLAG = 1, NMB_ANSWER_COUNT_ARG = 2, NMB_ANSWER_FLAG_ARG = 3};
const char *nmb_device_answer_selector(size_t index, uint32_t *kind /* NMB_ANSWER_* */); /* NULL past the last */
bool nmb_device_answer(const NmbDevice *, const char *selector, uint64_t arg, uint64_t *out); /* false: no answer, nmb_last_error says why */
size_t nmb_device_vendor_name(const NmbDevice *, char *out, size_t size);
size_t nmb_device_family_waivers(const NmbDevice *, char *out, size_t size); /* the target families' rows not met, one family per line */
uint64_t nmb_device_linear_bytes_per_row(const NmbDevice *, uint64_t format, uint64_t width); /* 0: refused */

typedef struct NmbBinaryArchive NmbBinaryArchive;
NmbBinaryArchive *nmb_binary_archive_new(NmbDevice *, const char *path /* NULL: empty */);
void nmb_binary_archive_release(NmbBinaryArchive *);
bool nmb_binary_archive_serialize(NmbBinaryArchive *, const char *path);

NmbBuffer *nmb_buffer_new(NmbDevice *, uint64_t length, uint64_t options, const void *bytes /* NULL: zeroed */);
/* Wraps page-aligned memory the caller keeps mapped until the buffer is released (an IOSurface's base, host pages). */
NmbBuffer *nmb_buffer_new_no_copy(NmbDevice *, void *pointer, uint64_t length, uint64_t options);
/* The same with Metal's deallocator: release(context, pointer, length) runs once, on any thread, when the pages' import is freed (the last
 * buffer and every command buffer using them are gone). A refused call (NULL) never runs it. */
NmbBuffer *nmb_buffer_new_no_copy_releasing(NmbDevice *, void *pointer, uint64_t length, uint64_t options,
                                            void (*release)(void *context, void *pointer, uint64_t length), void *context);
void nmb_buffer_release(NmbBuffer *);
/* The CPU pointer and the GPU address are the buffer's for its life: once either is handed out the buffer is never discarded. */
void *nmb_buffer_contents(const NmbBuffer *);
bool nmb_buffer_imported_by_pointer(const NmbBuffer *);
bool nmb_buffer_associate_surface(const NmbBuffer *, uint32_t surface_id,
                                  bool (*associate)(uint64_t memory, uint64_t bytes, uint32_t surface_id));
uint64_t nmb_buffer_length(const NmbBuffer *);
uint64_t nmb_buffer_gpu_address(const NmbBuffer *);
/* A command buffer names the resource from the hold until the unhold (its completion, or its release without a commit): the
 * resource is not discarded meanwhile. The hold comes before the command that names the resource is encoded. It answers true where
 * the resource is discarded at that moment: its caller names it without having set it NonVolatile first, and the command will find
 * it placed again, emptied. */
bool nmb_buffer_hold(const NmbBuffer *);
void nmb_buffer_unhold(const NmbBuffer *);

struct NmbTextureDescriptor {
    uint64_t type, format, width, height, depth, levels, samples, array_length, usage, options;
    uint64_t rotation, framebuffer_only, is_drawable;
    uint64_t swizzle; /* RGBA bytes, bit 32 marks an explicit value; zero means identity */
    uint64_t allow_gpu_optimized_contents;
};
/* Heaps: type 0 automatic / 1 placement; offset UINT64_MAX asks an automatic heap to place the resource. */
NmbHeap *nmb_heap_new(NmbDevice *, uint64_t type, uint64_t size, uint64_t options);
void nmb_heap_release(NmbHeap *);
uint64_t nmb_heap_size(const NmbHeap *);
uint64_t nmb_heap_used_size(const NmbHeap *);
uint64_t nmb_heap_allocated_size(const NmbHeap *);
uint64_t nmb_heap_max_available_size(const NmbHeap *, uint64_t alignment);
uint64_t nmb_heap_set_purgeable_state(const NmbHeap *, uint64_t state);
bool nmb_heap_hold(const NmbHeap *);
void nmb_heap_unhold(const NmbHeap *);
NmbBuffer *nmb_heap_new_buffer(const NmbHeap *, uint64_t length, uint64_t options, uint64_t offset);
NmbTexture *nmb_heap_new_texture(const NmbHeap *, const struct NmbTextureDescriptor *, uint64_t offset);
bool nmb_device_heap_texture_size_and_align(const NmbDevice *, const struct NmbTextureDescriptor *, uint64_t out[2]); /* size, align */
bool nmb_device_heap_buffer_size_and_align(const NmbDevice *, uint64_t length, uint64_t options, uint64_t out[2]);
NmbTexture *nmb_texture_new(NmbDevice *, const struct NmbTextureDescriptor *);
/* A linear texture over a buffer's bytes; iosurface marks the buffer as standing for a surface without planes (Metal's IOSurface rules). */
NmbTexture *nmb_texture_new_on_buffer(NmbBuffer *, const struct NmbTextureDescriptor *, uint64_t offset, uint64_t bytes_per_row, bool iosurface);
// A texture over a surface with planes; a two-plane surface gives its OSType, the asked plane, its size, plane 1's offset and rows,
// and optional kIOSurfaceYCbCrMatrix attachment string (NULL if unset).
NmbTexture *nmb_texture_new_on_surface(NmbBuffer *, const struct NmbTextureDescriptor *, uint64_t offset, uint64_t bytes_per_row,
                                       uint32_t pixel_format, uint64_t plane, uint64_t width, uint64_t height, uint64_t chroma_offset,
                                       uint64_t chroma_bytes_per_row, const char *ycbcr_matrix);
/* Two-plane YCbCr surface textures: made over their planes alone, made with their converted image, images made later at a slot
   binding, textures over their planes another call made whole, converted images alive and their bytes; then textures whose planes
   are read in place and those that keep their image alone by reason (device, layout, swizzle, offset, elements, reach, view). */
bool nmb_ycbcr_surface_counts(const NmbDevice *, uint64_t out[14]);
NmbTexture *nmb_texture_new_linear(NmbBuffer *, const struct NmbTextureDescriptor *, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image);
/* whole: a view of every level and slice as format; else levels and slices are {start, count} and kind the view's texture type. */
NmbTexture *nmb_texture_new_view(NmbTexture *, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2], bool whole);
/* setPurgeableState: with Metal's raw state; the answer's raw state, 0 where it fails. A discarded resource answers Empty: to
 * NonVolatile after it is placed again, to a query and to Volatile without being placed. Bit 8 (NMB_PURGE_AGAIN_FAILED) is set where
 * placing it again failed: the low byte is still Empty, the reason is nmb_last_error, and the next use tries again. The heap's
 * nmb_heap_set_purgeable_state answers the same way. */
#define NMB_PURGE_AGAIN_FAILED 0x100ull
uint64_t nmb_texture_set_purgeable_state(const NmbTexture *, uint64_t state);
uint64_t nmb_buffer_set_purgeable_state(const NmbBuffer *, uint64_t state);
bool nmb_texture_hold(const NmbTexture *);
void nmb_texture_unhold(const NmbTexture *);
uint64_t nmb_texture_allocated_size(const NmbTexture *);
uint64_t nmb_device_current_allocated_size(const NmbDevice *);
bool nmb_texture_make_aliasable(const NmbTexture *);
bool nmb_texture_is_aliasable(const NmbTexture *);
bool nmb_buffer_make_aliasable(const NmbBuffer *);
bool nmb_buffer_is_aliasable(const NmbBuffer *);
NmbTexture *nmb_texture_new_view_swizzle(NmbTexture *, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2], uint64_t swizzle);
uint32_t nmb_function_constant_count(const NmbFunction *);
size_t nmb_function_constant_name_size(const NmbFunction *, uint32_t at);
bool nmb_function_constant_at(const NmbFunction *, uint32_t at, char *name, size_t capacity, uint64_t *index, uint64_t *data_type, bool *required);
int32_t nmb_function_attribute_count(const NmbFunction *);
size_t nmb_function_attribute_at(const NmbFunction *, uint32_t at, char *name, size_t capacity, uint64_t facts[5]);
bool nmb_render_set_viewports(NmbEncoder *, const double *values, size_t count);
bool nmb_render_set_scissors(NmbEncoder *, const uint64_t *values, size_t count);
void nmb_texture_release(NmbTexture *);
void nmb_texture_describe(const NmbTexture *, struct NmbTextureDescriptor *out);
bool nmb_texture_replace(NmbTexture *, const uint64_t region[6], uint64_t level, uint64_t slice, const void *bytes, uint64_t bytes_per_row,
                         uint64_t bytes_per_image, uint64_t length);
bool nmb_texture_get_bytes(const NmbTexture *, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length,
                           const uint64_t region[6], uint64_t level, uint64_t slice);
void nmb_texture_enable_external_standing(const NmbTexture *);
void nmb_texture_invalidate_standing(const NmbTexture *);

/* A metallib (a universal one gives its AIR64 slice), or with air set bare AIR bitcode. */
NmbLibrary *nmb_library_new(NmbDevice *, const void *bytes, size_t length, bool air);
void nmb_library_release(NmbLibrary *);
uint64_t nmb_library_type(const NmbLibrary *);
size_t nmb_library_install_name(const NmbLibrary *, char *out, size_t size);
uint32_t nmb_library_function_count(const NmbLibrary *);
size_t nmb_library_function_name(const NmbLibrary *, uint32_t index, char *out, size_t size);

/* Dynamic libraries (MTLDynamicLibrary). */
NmbDynamicLibrary *nmb_dynamic_library_new(NmbDevice *, NmbLibrary *);
NmbDynamicLibrary *nmb_dynamic_library_new_with_url(NmbDevice *, const char *path);
void nmb_dynamic_library_release(NmbDynamicLibrary *);
size_t nmb_dynamic_library_install_name(const NmbDynamicLibrary *, char *out, size_t size);
bool nmb_dynamic_library_serialize(const NmbDynamicLibrary *, const char *path);
NmbFunction *nmb_function_new(NmbLibrary *, const char *name);
/* A function specialized with constant values (newFunctionWithName:constantValues:error:): type is Metal's MTLDataType, name is null for an
 * indexed value; bytes holds the value's bytes. */
struct NmbConstant {uint64_t type, index; const char *name; const void *bytes; uint64_t length;};
NmbFunction *nmb_function_new_specialized(NmbLibrary *, const char *name, const struct NmbConstant *constants, uint32_t count);
// The library's function with every function constant it declares set to zero (shader priming), or null.
NmbFunction *nmb_function_new_zero_constants(NmbLibrary *, const char *name);
/* nmb_function_new_specialized, with every declared constant the caller left out set to zero (false for a bool). */
NmbFunction *nmb_function_new_specialized_zero_rest(NmbLibrary *, const char *name, const struct NmbConstant *constants, uint32_t count);
/* newFunctionWithDescriptor:error: preserves MTLFunctionOptions (including MTLFunctionOptionCompileToBinary) and specializedName. */
NmbFunction *nmb_function_new_with_descriptor(NmbLibrary *, const char *name, const char *specialized_name,
                                              const struct NmbConstant *constants, uint32_t count, bool has_constants,
                                              uint64_t options);
void nmb_function_release(NmbFunction *);
bool nmb_function_set_specialized_name(NmbFunction *, const char *);
uint64_t nmb_function_options(const NmbFunction *);
/* Metal's MTLFunctionType (1 vertex, 2 fragment, 3 kernel, ...). */
uint64_t nmb_function_type(const NmbFunction *);
uint64_t nmb_function_patch_type(const NmbFunction *);              /* MTLPatchType */
int64_t nmb_function_patch_control_point_count(const NmbFunction *); /* -1: no patch, or no count stated */

NmbComputePipeline *nmb_compute_pipeline_new(NmbDevice *, NmbFunction *);
void nmb_compute_pipeline_release(NmbComputePipeline *);
uint64_t nmb_compute_pipeline_max_threads(const NmbComputePipeline *);
uint64_t nmb_compute_pipeline_execution_width(const NmbComputePipeline *);
uint64_t nmb_compute_pipeline_static_threadgroup_memory(const NmbComputePipeline *);
uint64_t nmb_compute_pipeline_imageblock_memory_length(const NmbComputePipeline *, const uint64_t dimensions[3]);

struct NmbColorAttachment {
    uint64_t format, write_mask, blending, source_rgb, destination_rgb, rgb_operation, source_alpha, destination_alpha, alpha_operation;
};
struct NmbVertexAttribute {uint64_t format, offset, buffer;};
struct NmbVertexLayout {uint64_t stride, step_function, step_rate;};
struct NmbRenderPipelineDescriptor {
    NmbFunction *vertex, *fragment;
    struct NmbColorAttachment colors[8];
    uint64_t depth_format, stencil_format, samples, topology, rasterization;
    uint64_t vertex_inputs; /* 0: no vertex descriptor */
    struct NmbVertexAttribute attributes[31];
    struct NmbVertexLayout layouts[31];
    /* A post-tessellation vertex function's state; tessellates 0 leaves it unset (zeroed descriptors stay untessellated). */
    struct NmbTessellation {
        uint64_t tessellates, max_factor, partition_mode, factor_format, factor_step_function, output_winding, control_point_index_type,
            factor_scale_enabled;
    } tessellation;
    /* vertexLinkedFunctions / fragmentLinkedFunctions .functions and .privateFunctions: visible functions each stage calls (RenderBox's
     * custom_blend fragment functions call theirs this way). Zero counts: none. */
    NmbFunction *const *vertex_linked; uint64_t vertex_linked_count;
    NmbFunction *const *vertex_private_linked; uint64_t vertex_private_linked_count;
    NmbFunction *const *fragment_linked; uint64_t fragment_linked_count;
    NmbFunction *const *fragment_private_linked; uint64_t fragment_private_linked_count;
    uint64_t indirect;   /* supportIndirectCommandBuffers */
    /* The private fixed-function state OpenGL on Metal sets on the descriptor (Apple SPI). present 0 (a zeroed descriptor): all of
     * Metal's defaults; otherwise every field is the descriptor's own. sample_coverage_bits is the float's bits. */
    struct NmbPrivateRenderState {
        uint64_t present, sample_mask, sample_coverage_bits, sample_coverage_invert, alpha_test_enabled, alpha_test_function,
            logic_operation_enabled, logic_operation, clip_distance_enable_mask, fragment_depth_compare_clamp_mask, open_gl_mode_enabled;
    } private_state;
    NmbFunction *const *vertex_binary_linked; uint64_t vertex_binary_linked_count;
    NmbFunction *const *fragment_binary_linked; uint64_t fragment_binary_linked_count;
    NmbDynamicLibrary *const *vertex_preloaded; uint64_t vertex_preloaded_count;
    NmbDynamicLibrary *const *fragment_preloaded; uint64_t fragment_preloaded_count;
    uint64_t support_adding_vertex_binary_functions;
    uint64_t support_adding_fragment_binary_functions;
    uint64_t max_vertex_call_stack_depth;
    uint64_t max_fragment_call_stack_depth;
};
NmbRenderPipeline *nmb_render_pipeline_new(NmbDevice *, const struct NmbRenderPipelineDescriptor *);
/* Descriptor binaryArchives and MTLPipelineOption bits. NULL options means defaults.
 * The archive array and its handles must remain valid for the duration of this call. */
struct NmbPipelineOptions {uint64_t flags; NmbBinaryArchive *const *archives; size_t archive_count;};
struct NmbComputePipelineDescriptor {
    NmbFunction *function;
    uint64_t max_threads, multiple_of_execution_width, indirect, max_call_stack_depth, adding_binary_functions;
    uint64_t mutability[31];
    /* linkedFunctions.functions and .privateFunctions: visible functions the kernel calls. */
    NmbFunction *const *linked; uint64_t linked_count;
    NmbFunction *const *private_linked; uint64_t private_linked_count;
    NmbFunction *const *binary_linked; uint64_t binary_linked_count;
    NmbDynamicLibrary *const *preloaded; uint64_t preloaded_count;
};
NmbComputePipeline *nmb_compute_pipeline_new_with_options(NmbDevice *, NmbFunction *, const struct NmbPipelineOptions *);
NmbComputePipeline *nmb_compute_pipeline_new_with_descriptor(NmbDevice *, const struct NmbComputePipelineDescriptor *, const struct NmbPipelineOptions *);
NmbRenderPipeline *nmb_render_pipeline_new_with_options(NmbDevice *, const struct NmbRenderPipelineDescriptor *, const struct NmbPipelineOptions *);
/* The archive makes the state as the matching new call does and keeps what it used (addRender/ComputePipelineFunctionsWithDescriptor:). */
bool nmb_binary_archive_add_render(NmbBinaryArchive *, const struct NmbRenderPipelineDescriptor *);
bool nmb_binary_archive_add_compute(NmbBinaryArchive *, NmbFunction *);
bool nmb_binary_archive_add_compute_descriptor(NmbBinaryArchive *, const struct NmbComputePipelineDescriptor *);
void nmb_render_pipeline_release(NmbRenderPipeline *);
/* Whether the pipeline's vertex function writes [[point_size]] (false for a null or tile pipeline). */
bool nmb_render_pipeline_writes_point_size(const NmbRenderPipeline *);
// A pipeline's reflection, as its creation's `reflection:` answers it, in JSON: {"vertex":[...],"fragment":[...]} for a render pipeline,
// {"bindings":[...]} for a compute pipeline; each binding has Metal's raw values and a buffer's nested struct/array/pointer types. Null: refused.
typedef struct NmbReflection NmbReflection;
NmbReflection *nmb_render_pipeline_reflection(const struct NmbRenderPipelineDescriptor *);
NmbReflection *nmb_compute_pipeline_reflection(const struct NmbComputePipelineDescriptor *);
const char *nmb_reflection_json(const NmbReflection *);
void nmb_reflection_release(NmbReflection *);

struct NmbSamplerDescriptor {
    uint64_t min_filter, mag_filter, mip_filter, s_address, t_address, r_address, border_color, normalized, max_anisotropy, compare, lod_average;
    float lod_min, lod_max;
};
NmbSampler *nmb_sampler_new(NmbDevice *, const struct NmbSamplerDescriptor *);
void nmb_sampler_release(NmbSampler *);

struct NmbStencil {uint64_t compare, failure, depth_failure, pass, read_mask, write_mask;};
struct NmbDepthStencilDescriptor {uint64_t compare, write; struct NmbStencil front, back;};
NmbDepthStencil *nmb_depth_stencil_new(NmbDevice *, const struct NmbDepthStencilDescriptor *);
void nmb_depth_stencil_release(NmbDepthStencil *);

NmbQueue *nmb_queue_new(NmbDevice *);
NmbQueue *nmb_queue_new_with_max_command_buffer_count(NmbDevice *, size_t);
void nmb_queue_release(NmbQueue *);
NmbCommandBuffer *nmb_command_buffer_new(NmbQueue *);
void nmb_command_buffer_release(NmbCommandBuffer *);
/* 1 storage dependency, 0 unrelated/already complete, -1 unknown (caller must wait).
 * Includes texture roots, buffer-backed textures, heaps and overlapping imported host ranges.
 * This frontend does not rebind/remap live backing ranges. */
int nmb_command_buffer_uses_buffer(const NmbCommandBuffer *, const NmbBuffer *);
int nmb_command_buffer_uses_texture(const NmbCommandBuffer *, const NmbTexture *);
/* The handler runs once, on a runtime thread, after the command buffer completed or failed. */
bool nmb_command_buffer_on_completed(NmbCommandBuffer *, void (*handler)(void *context), void *context);
/* Runs on actual scheduling, before completion. Not called if submission fails before scheduling.
 * The caller keeps context alive until completion (or a refused commit). */
bool nmb_command_buffer_on_scheduled(NmbCommandBuffer *, void (*handler)(void *context), void *context);
bool nmb_command_buffer_commit(NmbCommandBuffer *);
/* Wait for scheduling and scheduled handlers only; false on a refused wait. */
bool nmb_command_buffer_wait_scheduled(NmbCommandBuffer *);
/* 0 completed in time, 1 timed out (timeout_ms 0 waits without a bound). */
int nmb_command_buffer_wait(NmbCommandBuffer *, uint64_t timeout_ms);
/* Metal's MTLCommandBufferStatus (0 not enqueued .. 4 completed, 5 error). */
uint64_t nmb_command_buffer_status(const NmbCommandBuffer *);
size_t nmb_command_buffer_error(const NmbCommandBuffer *, char *out, size_t size);
// Metal's MTLCommandBufferError code, or 0 for no error / a translation-runtime refusal.
uint64_t nmb_command_buffer_metal_error_code(const NmbCommandBuffer *);
double nmb_command_buffer_gpu_time(const NmbCommandBuffer *, bool end);
/* Calibrated hardware GPU start/end timestamps in monotonic nanoseconds (out[0]=start, out[1]=end). */
bool nmb_command_buffer_gpu_time_nanos(const NmbCommandBuffer *, uint64_t out[2]);
/* Simultaneous CPU & GPU hardware timestamps in nanoseconds (VK_KHR_calibrated_timestamps / CP_ALWAYS_ON_COUNTER). */
bool nmb_device_sample_timestamps(const NmbDevice *, uint64_t *cpu_ns, uint64_t *gpu_ns);
// Runtime-clock ns: first submission begins, last submission begins, settled device start/end, completion turn.
bool nmb_command_buffer_scanout_timing(const NmbCommandBuffer *, uint64_t times[5]);
bool nmb_command_buffer_track_scanout_submission(const NmbCommandBuffer *);
bool nmb_command_buffer_scanout_submission_signal(const NmbCommandBuffer *, uint64_t signal[3]);

/* Events: an MTLEvent (shared false) or an MTLSharedEvent within this process. */
NmbEvent *nmb_event_new(NmbDevice *, bool shared);
NmbEvent *nmb_shared_event_new_direct(NmbDevice *);
bool nmb_shared_event_raw_vk(const NmbEvent *, uint64_t *vk_device, uint64_t *vk_semaphore);
void nmb_event_release(NmbEvent *);
uint64_t nmb_shared_event_value(const NmbEvent *);
bool nmb_shared_event_set_value(NmbEvent *, uint64_t value);
/* true once the value is reached within timeout_ms */
bool nmb_shared_event_wait(NmbEvent *, uint64_t value, uint64_t timeout_ms);
/* handler(context, value) runs once on the bridge's listener thread when the value is reached (at once if it already is). */
bool nmb_shared_event_notify(NmbEvent *, uint64_t value, void (*handler)(void *context, uint64_t value), void *context);
bool nmb_command_buffer_signal_event(NmbCommandBuffer *, NmbEvent *, uint64_t value);
bool nmb_command_buffer_wait_event(NmbCommandBuffer *, NmbEvent *, uint64_t value);
NmbFence *nmb_fence_new(NmbDevice *);
void nmb_fence_release(NmbFence *);
/* stages: Metal's MTLRenderStages for a render encoder, ignored otherwise */
bool nmb_encoder_update_fence(NmbEncoder *, NmbFence *, uint64_t stages);
bool nmb_encoder_wait_fence(NmbEncoder *, NmbFence *, uint64_t stages);

NmbEncoder *nmb_compute_encoder_new(NmbCommandBuffer *);
NmbEncoder *nmb_compute_encoder_new_with_dispatch_type(NmbCommandBuffer *, uint64_t dispatch_type);
NmbEncoder *nmb_blit_encoder_new(NmbCommandBuffer *);
struct NmbPassAttachment {
    NmbTexture *texture;
    uint64_t level, slice, depth_plane, load, store;
    double clear[4]; /* color, or clear[0] depth / stencil */
    NmbTexture *resolve_texture;
    uint64_t resolve_level, resolve_slice, resolve_depth_plane, resolve_filter;
};
struct NmbRenderPassDescriptor {
    struct NmbPassAttachment colors[8], depth, stencil;
    uint64_t width, height, array_length, samples;
    NmbBuffer *visibility; /* the pass's visibility result buffer, or null */
    uint64_t tile_width, tile_height, imageblock_sample_length, threadgroup_memory_length; /* 0: Metal's defaults */
    const NmbRateMap *rate_map; /* MTLRenderPassDescriptor.rasterizationRateMap, or null */
};
NmbEncoder *nmb_render_encoder_new(NmbCommandBuffer *, const struct NmbRenderPassDescriptor *);
bool nmb_encoder_end(NmbEncoder *);
void nmb_encoder_discard(NmbEncoder *);

/* stage: 0 compute, 1 vertex, 2 fragment, 3 tile, 4 object, 5 mesh */
bool nmb_encoder_set_buffer(NmbEncoder *, uint32_t stage, NmbBuffer *, uint64_t offset, uint32_t index);
bool nmb_encoder_set_buffer_offset(NmbEncoder *, uint32_t stage, uint64_t offset, uint32_t index);
bool nmb_encoder_set_bytes(NmbEncoder *, uint32_t stage, const void *bytes, size_t length, uint32_t index);
bool nmb_encoder_set_texture(NmbEncoder *, uint32_t stage, NmbTexture *, uint32_t index);
bool nmb_encoder_set_sampler(NmbEncoder *, uint32_t stage, NmbSampler *, uint32_t index);
// The tile stage of a render encoder is stage 3 of the nmb_encoder_set_* binders. A tile pipeline is a render pipeline state made
// from a tile descriptor (newRenderPipelineStateWithTileDescriptor:): formats are MTLPixelFormat values, 0 for no attachment.
typedef struct {
 NmbFunction *tile;
 uint64_t formats[8];
 uint64_t samples;
 uint64_t threadgroup_matches_tile;
 uint64_t max_threads;
 uint64_t max_call_stack_depth;
 uint64_t adding_binary_functions;
 uint64_t mutability[31];
 NmbFunction *const *linked;
 uint64_t linked_count;
 NmbFunction *const *private_linked;
 uint64_t private_linked_count;
 NmbFunction *const *binary_linked;
 uint64_t binary_linked_count;
 NmbDynamicLibrary *const *preloaded;
 uint64_t preloaded_count;
} NmbTilePipelineDescriptor;
NmbRenderPipeline *nmb_tile_pipeline_new(NmbDevice *, const NmbTilePipelineDescriptor *, const struct NmbPipelineOptions *options);
bool nmb_render_tile_size(NmbEncoder *, uint64_t *size);   // width, height
bool nmb_render_dispatch_threads_per_tile(NmbEncoder *, const uint64_t *threads);   // width, height, depth
bool nmb_render_dispatch_threads_per_tile_in_region(NmbEncoder *, const uint64_t *threads, const uint64_t *region);
bool nmb_render_set_threadgroup_memory_length(NmbEncoder *, uint64_t length, uint64_t offset, uint32_t index);

bool nmb_compute_set_pipeline(NmbEncoder *, NmbComputePipeline *);
bool nmb_compute_set_threadgroup_memory(NmbEncoder *, uint32_t length, uint32_t index);
bool nmb_compute_set_imageblock_size(NmbEncoder *, uint64_t width, uint64_t height);
bool nmb_compute_dispatch(NmbEncoder *, const uint64_t size[3], const uint64_t per_group[3], bool threads);
bool nmb_compute_dispatch_indirect(NmbEncoder *, NmbBuffer *, uint64_t offset, const uint64_t per_group[3]);
bool nmb_compute_memory_barrier_scope(NmbEncoder *, uint64_t scope);
bool nmb_compute_memory_barrier_resources(NmbEncoder *, const uint32_t *kinds, void *const *resources, size_t count);

bool nmb_render_set_pipeline(NmbEncoder *, NmbRenderPipeline *);
bool nmb_render_set_depth_stencil(NmbEncoder *, NmbDepthStencil *);
bool nmb_render_set_viewport(NmbEncoder *, const double viewport[6]);
bool nmb_render_set_scissor(NmbEncoder *, const uint64_t rect[4]);
bool nmb_render_set_raster(NmbEncoder *, uint64_t cull_mode, uint64_t winding, uint64_t fill_mode);
bool nmb_render_set_stencil_reference(NmbEncoder *, uint32_t front, uint32_t back);
/* Deferred store action (pass opened with MTLStoreActionUnknown): which 0 colour[index], 1 depth, 2 stencil. */
bool nmb_render_set_store_action(NmbEncoder *, uint32_t which, uint32_t index, uint64_t action);
bool nmb_render_set_blend_color(NmbEncoder *, const float color[4]);
bool nmb_render_set_depth_bias(NmbEncoder *, float bias, float slope_scale, float clamp);
bool nmb_render_set_line_width(NmbEncoder *, float width);
/* GL-on-Metal SPI: setProvokingVertexMode: (0 first vertex, 1 last), setPrimitiveRestartEnabled:index:, setViewportTransformEnabled:
 * (false is refused: Vulkan has no switch), setAlphaTestReferenceValue:. */
bool nmb_render_set_provoking_vertex_mode(NmbEncoder *, uint64_t mode);
bool nmb_render_set_primitive_restart(NmbEncoder *, bool enabled, uint64_t index);
bool nmb_render_set_viewport_transform_enabled(NmbEncoder *, bool enabled);
bool nmb_render_set_alpha_test_reference(NmbEncoder *, float value);
/* The runtime's window flip (runtime patch 0081): height > 0 is the height the frontend renders the pass mirrored about (its yInvert
 * emulation); a GL fragment function then reads gl_FragCoord.y as height - y, gl_PointCoord.y as 1 - y and dFdy negated. 0: no flip. */
bool nmb_render_set_window_flip(NmbEncoder *, float height);
/* setColorResolveTexture:slice:depthPlane:level:atIndex: (SPI): the attachment resolves into the texture (null: nowhere) as the pass ends. */
bool nmb_render_set_color_resolve_target(NmbEncoder *, NmbTexture *, uint64_t slice, uint64_t depth_plane, uint64_t level, uint32_t index);
bool nmb_render_set_visibility_mode(NmbEncoder *, uint64_t mode, uint64_t offset);
bool nmb_render_draw(NmbEncoder *, uint64_t primitive, uint32_t start, uint32_t count, uint32_t instances, uint32_t base_instance);
bool nmb_render_draw_indexed(NmbEncoder *, uint64_t primitive, uint32_t count, uint64_t index_type, NmbBuffer *indices, uint64_t offset,
                             uint32_t instances, int32_t base_vertex, uint32_t base_instance);
bool nmb_render_draw_indirect(NmbEncoder *, uint64_t primitive, NmbBuffer *indirect, uint64_t indirect_offset);
bool nmb_render_draw_indexed_indirect(NmbEncoder *, uint64_t primitive, uint64_t index_type, NmbBuffer *indices, uint64_t index_offset,
                                      NmbBuffer *indirect, uint64_t indirect_offset);
/* Intra-pass memory barriers on a render encoder (memoryBarrierWithScope:afterStages:beforeStages: and
 * memoryBarrierWithResources:count:afterStages:beforeStages:). Resource kinds match nmb_encoder_use_resource (0 buffer, 1 texture, 2 ICB). */
bool nmb_render_memory_barrier_scope(NmbEncoder *, uint64_t scope, uint64_t after_stages, uint64_t before_stages);
bool nmb_render_memory_barrier_resources(NmbEncoder *, const uint32_t *kinds, void *const *resources, size_t count,
                                         uint64_t after_stages, uint64_t before_stages);
/* NULL buffer unsets it. */
bool nmb_render_set_tessellation_factor_buffer(NmbEncoder *, NmbBuffer *, uint64_t offset, uint64_t instance_stride);
bool nmb_render_set_tessellation_factor_scale(NmbEncoder *, float scale);
/* NULL indirect: patch_start, patch_count, instances and base_instance; otherwise read from it. NULL control_point_index: the patches'
 * own control points. NULL patch_index: patches patch_start + i. */
bool nmb_render_draw_patches(NmbEncoder *, uint32_t control_points, uint32_t patch_start, uint32_t patch_count, NmbBuffer *patch_index,
                             uint64_t patch_index_offset, NmbBuffer *control_point_index, uint64_t control_point_index_offset,
                             uint32_t instances, uint32_t base_instance, NmbBuffer *indirect, uint64_t indirect_offset);

bool nmb_blit_copy_buffer(NmbEncoder *, NmbBuffer *source, uint64_t source_offset, NmbBuffer *destination, uint64_t destination_offset,
                          uint64_t size);
bool nmb_blit_fill_buffer(NmbEncoder *, NmbBuffer *, uint64_t start, uint64_t end, uint8_t value);
/* origins and sizes are x,y,z / width,height,depth */
bool nmb_blit_copy_texture(NmbEncoder *, NmbTexture *source, uint64_t source_slice, uint64_t source_level, const uint64_t source_origin[3],
                           const uint64_t size[3], NmbTexture *destination, uint64_t destination_slice, uint64_t destination_level,
                           const uint64_t destination_origin[3]);
bool nmb_blit_buffer_to_texture(NmbEncoder *, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image,
                                const uint64_t size[3], NmbTexture *destination, uint64_t slice, uint64_t level, const uint64_t origin[3]);
bool nmb_blit_texture_to_buffer(NmbEncoder *, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                                const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                                uint64_t bytes_per_image);
bool nmb_blit_generate_mipmaps(NmbEncoder *, NmbTexture *);
uint64_t nmb_command_buffer_diagnostic_id(const NmbCommandBuffer *buffer);
void nmb_gpu_diagnostic_hook(void (*hook)(uint32_t,uint64_t,uint64_t,uint64_t));
/* Turnip's tu_darwin_last_refusal, once the driver is loaded: the bridge appends its text to an out-of-memory error. */
void nmb_set_driver_refusal_reader(size_t (*reader)(char *, size_t));
/* Argument encoders (MTLArgumentEncoder) over the runtime's ArgumentEncoder. */
typedef struct NmbArgumentEncoder NmbArgumentEncoder;
typedef struct NmbIcb NmbIcb;
NmbArgumentEncoder *nmb_argument_encoder_from_function(NmbFunction *, uint32_t index);
typedef struct NmbArgumentDescriptor { uint64_t data_type, index, array_length, access, texture_type, constant_block_alignment; } NmbArgumentDescriptor;
NmbArgumentEncoder *nmb_argument_encoder_from_arguments(NmbDevice *, const NmbArgumentDescriptor *arguments, size_t count);
NmbArgumentEncoder *nmb_argument_encoder_nested(NmbArgumentEncoder *, uint32_t index);
void nmb_argument_encoder_release(NmbArgumentEncoder *);
bool nmb_argument_encoder_sizes(const NmbArgumentEncoder *, uint64_t out[2]);   /* encoded length, alignment */
bool nmb_argument_encoder_set_argument_buffer(NmbArgumentEncoder *, NmbBuffer *, uint64_t start_offset, uint64_t element);
bool nmb_argument_encoder_set_buffer(NmbArgumentEncoder *, NmbBuffer *, uint64_t offset, uint32_t index);
bool nmb_argument_encoder_set_texture(NmbArgumentEncoder *, NmbTexture *, uint32_t index);
bool nmb_argument_encoder_set_sampler(NmbArgumentEncoder *, NmbSampler *, uint32_t index);
bool nmb_argument_encoder_set_render_pipeline(NmbArgumentEncoder *, NmbRenderPipeline *, uint32_t index);
bool nmb_argument_encoder_set_compute_pipeline(NmbArgumentEncoder *, NmbComputePipeline *, uint32_t index);
bool nmb_argument_encoder_set_icb(NmbArgumentEncoder *, NmbIcb *, uint32_t index);
void *nmb_argument_encoder_constant_data(NmbArgumentEncoder *, uint32_t index);

/* Indirect command buffers (MTLIndirectCommandBuffer). */
struct NmbIcbDescriptor {
    uint64_t command_types, inherit_pipeline_state, inherit_buffers, max_vertex_buffers, max_fragment_buffers, max_kernel_buffers;
};
struct NmbIcbCommand {
    uint32_t op, index;
    void *pipeline;
    NmbBuffer *buffer;
    uint64_t offset, primitive, a, b, c, d;
    int64_t base_vertex;
    uint64_t size[6];
};
NmbIcb *nmb_icb_new(NmbDevice *, const struct NmbIcbDescriptor *, uint64_t max_count, uint64_t options);
void nmb_icb_release(NmbIcb *);
bool nmb_icb_info(const NmbIcb *, uint64_t out[2]);   /* size, gpu resource id */
bool nmb_icb_reset(NmbIcb *, uint64_t location, uint64_t length);
bool nmb_icb_render_command(NmbIcb *, uint64_t at, const struct NmbIcbCommand *);
bool nmb_icb_compute_command(NmbIcb *, uint64_t at, const struct NmbIcbCommand *);
bool nmb_encoder_execute_icb(NmbEncoder *, NmbIcb *, uint64_t location, uint64_t length);
/* useResource: kind 0 NmbBuffer, 1 NmbTexture, 2 NmbIcb; stages 0 = vertex|fragment (render encoders). */
bool nmb_encoder_use_resource(NmbEncoder *, uint32_t kind, void *resource, uint64_t usage, uint64_t stages);
/* useHeap: stages 0 = vertex|fragment (render encoders), ignored on compute encoders. */
bool nmb_encoder_use_heap(NmbEncoder *, NmbHeap *heap, uint64_t stages);

/* Additional binary functions, function handles, and visible function tables (MTLVisibleFunctionTable / MTLFunctionHandle). */
NmbComputePipeline *nmb_compute_pipeline_add_binary_functions(const NmbComputePipeline *, NmbFunction *const *functions, uint64_t count);
NmbRenderPipeline *nmb_render_pipeline_add_binary_functions(const NmbRenderPipeline *, NmbFunction *const *vertex, uint64_t vertex_count,
                                                            NmbFunction *const *fragment, uint64_t fragment_count,
                                                            NmbFunction *const *tile, uint64_t tile_count);
NmbFunctionHandle *nmb_compute_pipeline_function_handle(const NmbComputePipeline *, const NmbFunction *);
NmbFunctionHandle *nmb_render_pipeline_function_handle(const NmbRenderPipeline *, const NmbFunction *, uint64_t stage);
void nmb_function_handle_release(NmbFunctionHandle *);
size_t nmb_function_handle_name(const NmbFunctionHandle *, char *out, size_t size);
bool nmb_function_handle_equal(const NmbFunctionHandle *, const NmbFunctionHandle *);
NmbVisibleFunctionTable *nmb_compute_pipeline_new_vft(const NmbComputePipeline *, uint64_t function_count);
NmbVisibleFunctionTable *nmb_render_pipeline_new_vft(const NmbRenderPipeline *, uint64_t function_count, uint64_t stage);
void nmb_vft_release(NmbVisibleFunctionTable *);
bool nmb_vft_set_function(const NmbVisibleFunctionTable *, const NmbFunctionHandle *, uint32_t index);
bool nmb_vft_set_functions(const NmbVisibleFunctionTable *, const NmbFunctionHandle *const *functions, size_t count, uint32_t first);
bool nmb_vft_info(const NmbVisibleFunctionTable *, uint64_t out[2]); /* gpu_resource_id, allocated_size */
/* stage: 0 compute, 1 vertex, 2 fragment, 3 tile */
bool nmb_encoder_set_vft(NmbEncoder *, uint32_t stage, const NmbVisibleFunctionTable *, uint32_t index);
bool nmb_argument_encoder_set_vft(NmbArgumentEncoder *, const NmbVisibleFunctionTable *, uint32_t index);

/* Rasterization rate maps (MTLRasterizationRateMap). */
struct NmbRateMapLayer {
    const float *horizontal; size_t horizontal_count;
    const float *vertical; size_t vertical_count;
};
struct NmbRateMapDescriptor {
    uint32_t screen_width, screen_height;
    const struct NmbRateMapLayer *layers; size_t layer_count;
    const char *label;
    uint64_t mutability;
};
NmbRateMap *nmb_rate_map_new(NmbDevice *, const struct NmbRateMapDescriptor *);
void nmb_rate_map_release(NmbRateMap *);
bool nmb_rate_map_reset(const NmbRateMap *, const struct NmbRateMapDescriptor *);
/* out: screen_w, screen_h, screen_d, gran_w, gran_h, gran_d, layer_count, param_size, param_align */
bool nmb_rate_map_info(const NmbRateMap *, uint64_t out[9]);
bool nmb_rate_map_physical_size(const NmbRateMap *, uint64_t layer, uint64_t out[3]);
bool nmb_rate_map_screen_to_physical(const NmbRateMap *, float x, float y, uint64_t layer, float out[2]);
bool nmb_rate_map_physical_to_screen(const NmbRateMap *, float x, float y, uint64_t layer, float out[2]);
bool nmb_rate_map_copy_parameters(const NmbRateMap *, NmbBuffer *, uint64_t offset);

/* Mesh & object render pipelines (MTLMeshRenderPipelineDescriptor) and mesh draws. */
struct NmbMeshPipelineDescriptor {
    NmbFunction *object, *mesh, *fragment;
    struct NmbColorAttachment colors[8];
    uint64_t depth_format, stencil_format, samples, rasterization;
    uint64_t alpha_to_coverage, alpha_to_one, indirect;
    uint64_t max_threads_object, max_threads_mesh, max_groups_mesh_grid;
    uint64_t object_multiple_of_width, mesh_multiple_of_width;
    uint64_t payload_memory_length, max_vertex_amplification_count;
    uint64_t required_object_tg[3], required_mesh_tg[3];
    NmbFunction *const *object_linked; uint64_t object_linked_count;
    NmbFunction *const *object_private_linked; uint64_t object_private_linked_count;
    NmbFunction *const *object_binary_linked; uint64_t object_binary_linked_count;
    NmbFunction *const *mesh_linked; uint64_t mesh_linked_count;
    NmbFunction *const *mesh_private_linked; uint64_t mesh_private_linked_count;
    NmbFunction *const *mesh_binary_linked; uint64_t mesh_binary_linked_count;
    NmbFunction *const *fragment_linked; uint64_t fragment_linked_count;
    NmbFunction *const *fragment_private_linked; uint64_t fragment_private_linked_count;
    NmbFunction *const *fragment_binary_linked; uint64_t fragment_binary_linked_count;
};
NmbRenderPipeline *nmb_mesh_pipeline_new(NmbDevice *, const struct NmbMeshPipelineDescriptor *, const struct NmbPipelineOptions *);
NmbReflection *nmb_mesh_pipeline_reflection(const struct NmbMeshPipelineDescriptor *);
bool nmb_binary_archive_add_mesh(NmbBinaryArchive *, const struct NmbMeshPipelineDescriptor *);
/* out: max_obj_tg, max_mesh_tg, obj_exec_w, mesh_exec_w, max_mesh_grid, req_obj[3], req_mesh[3] */
bool nmb_render_pipeline_mesh_info(const NmbRenderPipeline *, uint64_t out[11]);
bool nmb_render_set_object_threadgroup_memory(NmbEncoder *, uint32_t length, uint32_t index);
bool nmb_render_draw_mesh_threadgroups(NmbEncoder *, const uint64_t grid[3], const uint64_t object_tg[3], const uint64_t mesh_tg[3]);
bool nmb_render_draw_mesh_threads(NmbEncoder *, const uint64_t threads[3], const uint64_t object_tg[3], const uint64_t mesh_tg[3]);
bool nmb_render_draw_mesh_threadgroups_indirect(NmbEncoder *, NmbBuffer *indirect, uint64_t offset, const uint64_t object_tg[3],
                                                const uint64_t mesh_tg[3]);

#ifdef __cplusplus
}
#endif
#endif
