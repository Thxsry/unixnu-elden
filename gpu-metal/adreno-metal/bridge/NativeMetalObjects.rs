// SPDX-License-Identifier: MIT
//! The bridge's Metal objects behind a C ABI (NativeMetalObjects.h): the metal2vulkan runtime's device, resources, states, queues,
//! command buffers and encoders as boxed handles for the Objective-C frontend. Raw Metal enumerations go through the runtime's own
//! checked conversions; a value it does not know fails the call (never a substitute). Failures leave their reason in a per-thread
//! string, and no call unwinds into C.

use metal2vulkan::bind::{RateMapDescriptor, RateMapLayerDescriptor, SamplerDescriptor};
use metal2vulkan::metal::state::{DepthStencilDescriptor, StencilDescriptor};
use metal2vulkan::library::{FunctionConstantValue, FunctionConstantValues, LibraryType};
use metal2vulkan::metal::{
    BarrierScope, IndirectCommandType, ResourceUsage, BlendFactor, BlendOperation, ColorWriteMask, CompareFunction, CullMode, DataType, FunctionOptions, IndexType, Mutability, PixelFormat, PrimitiveTopologyClass,
    PrimitiveType, RenderStages, SamplerAddressMode, SamplerBorderColor, SamplerMinMagFilter, SamplerMipFilter, StencilOperation, TextureType,
    TessellationControlPointIndexType, TessellationFactorFormat, TessellationFactorStepFunction, TessellationPartitionMode, TextureUsage,
    TextureSwizzle, TextureSwizzleChannels, TriangleFillMode, VertexFormat, VertexStepFunction, Winding,
};
use metal2vulkan::pipeline::{
    ColorAttachmentDescriptor, ComputePipelineDescriptor, DynamicLibraries, LinkedFunction, LinkedFunctions, MeshPipelineDescriptor,
    RenderPipelineDescriptor, StageSource, TessellationDescriptor, TileRenderPipelineDescriptor, VertexAttributeDescriptor,
    VertexBufferLayoutDescriptor, VertexDescriptor,
};
use metal2vulkan_runtime::{
    ArgumentEncoder, CompositorSchedPolicy, Coordinate2D, DrawPrimitiveType, DynamicLibrary, FunctionDescriptor, FunctionHandle, IndirectCommandBuffer, IndirectCommandBufferDescriptor, RasterizationRateMap, RenderPipelineFunctionsDescriptor, ResourceRef,
    BinaryArchive, BinaryArchiveDescriptor, BlitCommandEncoder, FamilyRow, FeatureRow, GpuFamily, RowState, BlitOption, Buffer, ClearColor, CommandBuffer, CommandQueue, ComputeCommandEncoder,
    ComputePipelineState, Deallocator, DebugMessage, DepthStencilState, Device, DeviceOptions, MessageSeverity, MessageSink, Event, EventRef, Fence, Function, Heap, HeapDescriptor, HeapType, HostMemory, IoSurfacePlane, IoSurfaceYCbCr, Library, LoadAction,
    Origin, PipelineOption, PipelineOptions, PurgeableState, PrivateCount, PrivateFlag, PrivateProperties, MAX_COLOR_ATTACHMENTS, Region, RenderCommandEncoder, RenderPassDescriptor, ResolveTarget, RenderPipelineState, ResourceOptions,
    SamplerState, ScissorRect, SharedEvent, SharedEventListener, Size, StoreAction, SurfaceYCbCrMatrix, Texture, TextureDescriptor, Viewport, VisibilityResultMode, VisibleFunctionTable, VisibleFunctionTableDescriptor,
    set_compositor_sched_policy,
};
use crate::purge::{Cause, Purge, Resource};
use std::cell::RefCell;
use std::ffi::{c_char, c_void, CStr};
use std::path::PathBuf;
use std::ptr::NonNull;
use std::time::Duration;
use metal2vulkan_runtime::{CommandBufferError, FailureOrigin, MultisampleDepthResolveFilter, MultisampleStencilResolveFilter};

thread_local! {
    static LAST: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
}

pub(crate) fn set_error(why: String) {
    // A refusal on a lost device names the place in the runtime that first recorded the loss.
    let why = match metal2vulkan_runtime::Device::lost_at() {
        // The place within the runtime's sources, not the build tree's path before them.
        Some((file, line)) if why.contains("DeviceLost") => {
            let file = file.rfind("/src/").map_or(file, |at| &file[at + 5..]);
            format!("{why} (lost at {file}:{line})")
        }
        _ => why,
    };
    LAST.with(|last| {
        let mut last = last.borrow_mut();
        last.clear();
        last.extend(why.bytes().filter(|b| *b != 0));
        last.push(0);
    });
}

/// Runs `body`, turning an error or a panic into the per-thread reason and `fallback`.
fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(body)) {
        Ok(Ok(value)) => value,
        Ok(Err(why)) => {
            set_error(why);
            fallback
        }
        Err(payload) => {
            let why = payload.downcast_ref::<String>().map(String::as_str)
                .or_else(|| payload.downcast_ref::<&str>().copied()).unwrap_or("unknown panic payload");
            set_error(format!("panic in the Metal runtime: {why}"));
            fallback
        }
    }
}

fn boxed<T>(value: T) -> *mut T {
    Box::into_raw(Box::new(value))
}

/// The object a handle points at.
fn get<'a, T>(handle: *const T) -> Result<&'a T, String> {
    // SAFETY: handles come from `boxed` and live until their release call (the header's contract).
    unsafe { handle.as_ref() }.ok_or_else(|| "null handle".to_string())
}

fn get_mut<'a, T>(handle: *mut T) -> Result<&'a mut T, String> {
    // SAFETY: as in `get`; an encoder is used by one thread at a time (Metal's rule).
    unsafe { handle.as_mut() }.ok_or_else(|| "null handle".to_string())
}

fn release<T>(handle: *mut T) {
    if !handle.is_null() {
        // SAFETY: from `boxed`, released once.
        drop(unsafe { Box::from_raw(handle) });
    }
}

fn copy_out(text: &str, out: *mut c_char, size: usize) -> usize {
    if !out.is_null() && size > 0 {
        let n = text.len().min(size - 1);
        // SAFETY: the caller's buffer holds `size` bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(text.as_ptr(), out as *mut u8, n);
            *out.add(n) = 0;
        }
    }
    text.len()
}

fn raw<T: TryFrom<u32>>(value: u64, what: &str) -> Result<T, String>
where
    T::Error: std::fmt::Debug,
{
    u32::try_from(value).ok().and_then(|v| T::try_from(v).ok()).ok_or_else(|| format!("{what} {value} is not a Metal value"))
}

/// Turnip's `tu_darwin_last_refusal` (the frontend hands it over once the driver is loaded): the stage of its BO making that refused
/// memory on the calling thread, with what held memory then, or empty. Zero until set.
static DRIVER_REFUSAL: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

/// Tell the bridge where the driver's last refusal for the calling thread is read.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_set_driver_refusal_reader(reader: Option<extern "C" fn(*mut c_char, usize) -> usize>) {
    DRIVER_REFUSAL.store(reader.map_or(0, |reader| reader as usize), std::sync::atomic::Ordering::Release);
}

fn driver_refusal() -> String {
    let at = DRIVER_REFUSAL.load(std::sync::atomic::Ordering::Acquire);
    if at == 0 {
        return String::new();
    }
    // SAFETY: the frontend stored the address of the driver's reader, which has this signature and lives as long as the driver is loaded.
    let reader: extern "C" fn(*mut c_char, usize) -> usize = unsafe { std::mem::transmute(at) };
    let mut buffer = [0 as c_char; 512];
    let length = reader(buffer.as_mut_ptr(), buffer.len()).min(buffer.len() - 1);
    let bytes: Vec<u8> = buffer[..length].iter().map(|&byte| byte as u8).collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

fn e<E: std::fmt::Debug>(what: &'static str) -> impl FnOnce(E) -> String {
    move |error| {
        let text = format!("{what}: {error:?}");
        // An out-of-memory error names only its kind: add the refusals this thread met last (which
        // allocation, its size and memory type, and its call stack's return addresses).
        // (VkResultCode(-5) is VK_ERROR_MEMORY_MAP_FAILED: a CPU view the task's address space has no room for.)
        if text.contains("OutOfMemory") || text.contains("VkResultCode(-5)") {
            let refused = metal2vulkan_runtime::last_out_of_memory();
            let driver = driver_refusal();
            if !refused.is_empty() || !driver.is_empty() {
                return format!("{text} [refused: {refused}] [turnip: {driver}]");
            }
        }
        text
    }
}

fn options(value: u64) -> Result<ResourceOptions, String> {
    ResourceOptions::from_raw(value).map_err(e("resource options"))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_error() -> *const c_char {
    LAST.with(|last| {
        let last = last.borrow();
        if last.is_empty() { c"".as_ptr() } else { last.as_ptr() as *const c_char }
    })
}

/// The GPU scanout's half-float conversion kernel (shaders/scanout_convert.ll), assembled to AIR at build time.
static SCANOUT_CONVERT_AIR: &[u8] = include_bytes!(env!("NMB_SCANOUT_AIR"));

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_scanout_convert_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = SCANOUT_CONVERT_AIR.len();
    }
    SCANOUT_CONVERT_AIR.as_ptr() as *const c_void
}

/// The runtime's kernel_function_constant_gate_fold fixture, assembled to AIR at build time.
static FUNCTION_CONSTANT_AIR: &[u8] = include_bytes!(env!("NMB_FC_AIR"));

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_fixture_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = crate::FIXTURE_AIR.len();
    }
    crate::FIXTURE_AIR.as_ptr() as *const c_void
}

/// # Safety
/// `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_constant_air(length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract.
    if let Some(length) = unsafe { length.as_mut() } {
        *length = FUNCTION_CONSTANT_AIR.len();
    }
    FUNCTION_CONSTANT_AIR.as_ptr() as *const c_void
}

// ---- device ----

pub struct NmbDevice(Device, std::sync::OnceLock<PrivateProperties>, std::sync::Mutex<NoCopyPages>, std::sync::Arc<Purge>);

impl NmbDevice {
    /// The runtime judges the private properties by the family rows once.
    fn private(&self) -> &PrivateProperties {
        self.1.get_or_init(|| self.0.private_properties())
    }
}

/// One program's pipeline records in the shader cache directory: each a 32-bit little-endian length and the record's bytes, appended in
/// the order they came, each distinct record once. Deleting the file only costs the next process its warm pass.
#[derive(Clone)]
struct PipelineRecords(std::sync::Arc<PipelineRecordsFile>);

struct PipelineRecordsFile {
    file: std::sync::Mutex<std::fs::File>,
    seen: std::sync::Mutex<std::collections::HashSet<u64>>,
    earlier: std::sync::Mutex<Vec<metal2vulkan_runtime::PipelineRecord>>,
}

fn record_hash(bytes: &[u8]) -> u64 {
    use std::hash::{Hash, Hasher};
    let mut hasher = std::collections::hash_map::DefaultHasher::new();
    bytes.hash(&mut hasher);
    hasher.finish()
}

/// Maximum distinct pipeline records retained per process so background system-wide priming or
/// unbounded churn cannot trigger multi-second warm-up storms on subsequent boots.
const MAX_PIPELINE_RECORDS: usize = 2048;

std::thread_local! {
    /// Suppresses recording of newly created pipelines on the current thread (used by the
    /// background whole-system shader primer so its ~19k system libraries never pollute
    /// `backboardd`'s per-process warm-up list).
    static SUPPRESS_PIPELINE_RECORDS: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_set_suppress_pipeline_records(suppress: bool) {
    SUPPRESS_PIPELINE_RECORDS.with(|flag| flag.set(suppress));
}

impl PipelineRecords {
    /// `None` where the directory takes no file (a sandbox's read-only cache) or the program has no name.
    fn open(cache: &str) -> Option<PipelineRecords> {
        let name = std::env::current_exe().ok()?.file_stem()?.to_string_lossy().into_owned();
        let legacy = PathBuf::from(cache).join(format!("pipeline-records-{name}.bin"));
        if legacy.exists() {
            let _ = std::fs::remove_file(&legacy);
        }
        let path = PathBuf::from(cache).join(format!("pipeline-records-v2-{name}.bin"));
        let kept = std::fs::read(&path).unwrap_or_default();
        let (mut seen, mut earlier) = (std::collections::HashSet::new(), Vec::new());
        let mut rest = kept.as_slice();
        while earlier.len() < MAX_PIPELINE_RECORDS {
            let Some((length, after)) = rest.split_first_chunk::<4>() else {
                break;
            };
            let Some((bytes, after)) = after.split_at_checked(u32::from_le_bytes(*length) as usize) else {
                break;
            };
            rest = after;
            if seen.insert(record_hash(bytes)) {
                earlier.extend(metal2vulkan_runtime::PipelineRecord::from_bytes(bytes));
            }
        }
        let file = std::fs::OpenOptions::new().create(true).append(true).open(&path).ok()?;
        Some(PipelineRecords(std::sync::Arc::new(PipelineRecordsFile {
            file: std::sync::Mutex::new(file),
            seen: std::sync::Mutex::new(seen),
            earlier: std::sync::Mutex::new(earlier),
        })))
    }

    fn keep(&self, record: &metal2vulkan_runtime::PipelineRecord) {
        use std::io::Write;
        if SUPPRESS_PIPELINE_RECORDS.with(|flag| flag.get()) {
            return;
        }
        let bytes = record.to_bytes();
        let Ok(length) = u32::try_from(bytes.len()) else {
            return;
        };
        let mut seen = self.0.seen.lock().unwrap_or_else(|e| e.into_inner());
        if seen.len() >= MAX_PIPELINE_RECORDS || !seen.insert(record_hash(&bytes)) {
            return;
        }
        drop(seen);
        let mut frame = Vec::with_capacity(bytes.len() + 4);
        frame.extend_from_slice(&length.to_le_bytes());
        frame.extend_from_slice(&bytes);
        // One write of the whole frame, so another process of this program appending to the file does not split it.
        let _ = self.0.file.lock().unwrap_or_else(|e| e.into_inner()).write_all(&frame);
    }

    fn take_earlier(&self) -> Vec<metal2vulkan_runtime::PipelineRecord> {
        std::mem::take(&mut *self.0.earlier.lock().unwrap_or_else(|e| e.into_inner()))
    }
}

/// Work placement: bit 1 lowers on the device's worker, bit 2 submits at commit.
/// iPadOS also supports bit 4 for warming earlier pipeline records. Defaults are
/// 3 on macOS and 7 on iPadOS; `NATIVE_METAL_FLOW` selects the bits.
fn flow_bits() -> u32 {
    static BITS: std::sync::OnceLock<u32> = std::sync::OnceLock::new();
    *BITS.get_or_init(|| {
        let bits = std::env::var("NATIVE_METAL_FLOW").ok().and_then(|value| value.trim().parse::<u32>().ok()).unwrap_or(7);
        if cfg!(target_os = "macos") { bits & 3 } else { bits }
    })
}

/// Whether the current process is the Apple display compositor (`backboardd` / `WindowServer`).
fn is_render_server() -> bool {
    static RENDER_SERVER: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *RENDER_SERVER.get_or_init(|| {
        unsafe extern "C" {
            fn getprogname() -> *const c_char;
        }
        // SAFETY: `getprogname` returns a static process-lifetime NUL-terminated string (or NULL).
        let ptr = unsafe { getprogname() };
        if ptr.is_null() {
            return false;
        }
        let name = unsafe { CStr::from_ptr(ptr) }.to_bytes();
        name == b"backboardd" || name == b"WindowServer"
    })
}

/// Whether a process name belongs to untrusted web/JIT/WebGL/WebGPU content that should retain
/// software guest shader bounds-checking (`ContainmentPolicy::Untrusted` + `GuestIsolation::On`).
/// Native iPadOS apps and daemons are already hardware-isolated by per-process SMMU TTBR0 in
/// `A830Smmu.cpp` plus Vulkan RobustImageAccess/RobustImageAccess2; unifying them with
/// `backboardd`'s `UnsafeOff`+`Off` profile unlocks 100% cache hit rate against the 765 MiB
/// `m2v-sys` system shader cache and eliminates the 2.5-4.0 ms/frame software bounds-check tax.
fn is_untrusted_web_process_name(name: &[u8]) -> bool {
    name == b"com.apple.WebKit.WebContent"
        || name == b"com.apple.WebKit.GPU"
        || name.starts_with(b"com.apple.WebKit.WebContent.")
        || name.starts_with(b"com.apple.WebKit.GPU.")
        || name.windows(b"WebContent".len()).any(|w| w == b"WebContent")
        || name.windows(b"WebKit.GPU".len()).any(|w| w == b"WebKit.GPU")
}

/// Whether the current process must keep software guest shader containment enabled.
fn needs_software_containment() -> bool {
    if std::env::var("NATIVE_METAL_UNTRUSTED_COMPOSITOR").as_deref() == Ok("1")
        || std::env::var("NATIVE_METAL_FORCE_UNTRUSTED").as_deref() == Ok("1")
    {
        return true;
    }
    static UNTRUSTED_WEB: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *UNTRUSTED_WEB.get_or_init(|| {
        if is_render_server() {
            return false;
        }
        unsafe extern "C" {
            fn getprogname() -> *const c_char;
        }
        // SAFETY: `getprogname` returns a static process-lifetime NUL-terminated string (or NULL).
        let ptr = unsafe { getprogname() };
        if ptr.is_null() {
            return false;
        }
        let name = unsafe { CStr::from_ptr(ptr) }.to_bytes();
        is_untrusted_web_process_name(name)
    })
}

/// Propagate the Apple display compositor's captured real-time/fixed scheduling policy to all
/// active and future user-interactive compositor runtime workers (PR #84).
///
/// # Safety
/// `policy` is either null or points to a valid `CompositorSchedPolicy`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_set_compositor_sched_policy(policy: *const CompositorSchedPolicy) {
    if policy.is_null() {
        return;
    }
    // SAFETY: caller passes a valid pointer to `CompositorSchedPolicy`.
    let captured = unsafe { *policy };
    if captured.valid != 0 {
        set_compositor_sched_policy(captured);
    }
}

/// # Safety
/// `loader` and `cache` are C strings.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_open(loader: *const c_char, cache: *const c_char) -> *mut NmbDevice {
    guard(std::ptr::null_mut(), || {
        if loader.is_null() || cache.is_null() {
            return Err("loader and cache are required".into());
        }
        // SAFETY: the caller's contract.
        let (loader, cache) = unsafe { (CStr::from_ptr(loader), CStr::from_ptr(cache)) };
        let render_server = is_render_server();
        let mut options = DeviceOptions::default();
        options.loader = Some(PathBuf::from(loader.to_string_lossy().into_owned()));
        let mut shader_cache = metal2vulkan_runtime::ShaderCacheOptions::in_directory(cache.to_string_lossy().into_owned());
        // The shared system shader cache (`m2v-sys`, filled by backboardd) holds cross-build driver
        // pipeline chunks plus per-build translated functions across all apps and system UI; a 512 MiB
        // cap fills across boots and triggers LRU evictions of hot render-server functions. Give the
        // render server 2 GiB headroom while keeping per-app caches at 512 MiB.
        shader_cache.capacity = if render_server { 2 << 30 } else { 512 << 20 };
        shader_cache.memory_capacity = if render_server { 64 << 20 } else { 24 << 20 };
        options.shader_cache = shader_cache;
        options.messages = Some(MessageSink::new(observe_message));
        // Render imported surfaces and padded buffers directly under the board policy.
        options.policy.host_page_textures = metal2vulkan::device::HostPageTexturePolicy::InPlaceWrites;
        options.policy.pipeline_waits = metal2vulkan::device::PipelineWaitPolicy::Exact;
        // Hardware per-process SMMU TTBR0 isolation (A830Smmu.cpp) plus Vulkan RobustImageAccess /
        // RobustImageAccess2 protects GPU memory across processes. Unify native iPadOS apps with
        // backboardd (`UnsafeOff` + `Off`) so their `DeviceProfile` fingerprint hits the 765 MiB
        // shared system shader cache and avoids the 2.5-4.0 ms/frame software bounds-check tax.
        // Keep `Untrusted` + `GuestIsolation::On` strictly for untrusted WebKit content/WebGL
        // processes (and explicit env overrides).
        if !needs_software_containment() {
            options.policy.containment = metal2vulkan::device::ContainmentPolicy::UnsafeOff;
            options.policy.isolation = metal2vulkan::device::GuestIsolation::Off;
        }
        // Render encoder calls are checked at the call and lowered on the device's lowering thread,
        // so both the compositor and regular app main/UI threads avoid inline lowering latency.
        // `metal-flow=` without bit 1 keeps lowering inline at the call.
        if flow_bits() & 1 != 0 {
            options.policy.render_lowering = metal2vulkan::device::RenderLoweringPolicy::Worker;
        }
        let records = (flow_bits() & 4 != 0).then(|| PipelineRecords::open(cache.to_string_lossy().as_ref())).flatten();
        if let Some(records) = records.clone() {
            options.pipeline_records = Some(std::sync::Arc::new(move |record| records.keep(&record)));
        }
        // Announcing every shadowed texture (e.g. small offset-64 glyph masks) floods warning counts;
        // keep it opt-in via NATIVE_METAL_LOG_SHADOWS=1 while preserving one-time notices & counters.
        if std::env::var("NATIVE_METAL_LOG_SHADOWS").as_deref() == Ok("1") {
            options.announce_each.insert(metal2vulkan_runtime::Degradation::ShadowedTexture);
        }
        let _ = SHADOW_LOG.set(PathBuf::from(cache.to_string_lossy().into_owned()).join("shadow.log"));
        open_runtime_diagnostics(cache.to_string_lossy().as_ref());
        let device = Device::system_default_with(&options).map_err(e("device"))?;
        if std::env::var("NATIVE_METAL_TILING_CHECK").as_deref() == Ok("1") {
            let settled = device.settle_tiling_cost_check(std::time::Duration::from_secs(3));
            eprintln!("native-metal tiling-check settled={settled}: {}", device.tiling_cost_check_report());
        }
        write_runtime_policy(&device);
        // No caller moves or detaches the pages of a no-copy buffer (the frontend has no rebind or detach): the encoders log no calls
        // to encode again and hold no surface's buffer per command, which every frame of the render server paid for.
        device.refuse_rebinds();
        // What this program made in earlier processes is made again in the background, below every other making.
        // Keep the render server's warm pass unbounded so compositor shaders stay hot; bound regular client processes
        // to 24 MiB so background warming does not bloat per-process footprint.
        if let Some(records) = records {
            let warm_budget = if render_server { u64::MAX } else { 24 << 20 };
            device.warm(records.take_earlier(), warm_budget);
        }
        let purge = Purge::new(&device);
        Ok(boxed(NmbDevice(device, std::sync::OnceLock::new(), std::sync::Mutex::default(), purge)))
    })
}

// What the runtime says through the device's sink, kept as numbers for the plugin's telemetry: each render VkPipeline making the
// creation log (METAL2VULKAN_LOG_PIPELINES) reports ("... made in <ms> ms[ after waiting <ms> ms for its turn]"), and the other
// messages by severity with the last warning's text.
static PIPELINE_MAKINGS: [std::sync::atomic::AtomicU64; 5] = [const { std::sync::atomic::AtomicU64::new(0) }; 5]; // n, us, max us, waited us, failed
static OTHER_MESSAGES: [std::sync::atomic::AtomicU64; 2] = [const { std::sync::atomic::AtomicU64::new(0) }; 2];      // info, warning or worse
static LAST_WARNING: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());
static WARNING_COUNTS: std::sync::Mutex<std::collections::BTreeMap<String, u64>> =
    std::sync::Mutex::new(std::collections::BTreeMap::new());

fn millis_after(text: &str, marker: &str) -> Option<f64> {
    let at = text.find(marker)? + marker.len();
    let rest = &text[at..];
    let end = rest.find(' ').unwrap_or(rest.len());
    rest[..end].parse().ok()
}

// The distinct reasons textures were given shadow images, their numbers masked, each written once to the cache directory's shadow.log
// with the first such texture's message, at most SHADOW_REASONS of them.
static SHADOW_LOG: std::sync::OnceLock<PathBuf> = std::sync::OnceLock::new();
static SHADOW_SEEN: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
const SHADOW_REASONS: usize = 64;

fn note_shadow(text: &str) {
    let masked: String = text.chars().map(|c| if c.is_ascii_digit() { '#' } else { c }).collect();
    let Ok(mut seen) = SHADOW_SEEN.lock() else { return };
    if seen.len() >= SHADOW_REASONS || seen.contains(&masked) {
        return;
    }
    seen.push(masked);
    if let Some(path) = SHADOW_LOG.get() {
        use std::io::Write;
        if let Ok(mut file) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
            let _ = writeln!(file, "{text}");
        }
    }
}

// NATIVE_METAL_WARNINGS=1: each kind of message (its id and the text's first 48 characters) the first time it comes, in full and
// with its severity, to standard error, for the first 400 kinds. The telemetry keeps only the last warning, and a degradation that
// draws nothing is otherwise silent.
const TIMING_LOG_LIMIT: usize = 512 * 1024;
struct TimingLog { file: std::fs::File, bytes: usize }
static TIMING_LOG: std::sync::OnceLock<std::sync::Mutex<TimingLog>> = std::sync::OnceLock::new();
static POLICY_LOG: std::sync::OnceLock<PathBuf> = std::sync::OnceLock::new();
static ENC_TIME_HOOK: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_set_encoder_times_hook(hook: Option<extern "C" fn(*const std::ffi::c_char)>) {
    ENC_TIME_HOOK.store(
        hook.map_or(0, |f| f as usize),
        std::sync::atomic::Ordering::Release,
    );
}

fn open_runtime_diagnostics(cache: &str) {
    if std::env::var_os("SHENG_DIAG").is_none() { return; }
    let root = PathBuf::from(cache);
    let _ = POLICY_LOG.set(root.join("runtime-policy.log"));
    if let Ok(file) = std::fs::OpenOptions::new().create(true).append(true).open(root.join("timing.log")) {
        let bytes = file.metadata().map_or(0, |m| m.len() as usize);
        let _ = TIMING_LOG.set(std::sync::Mutex::new(TimingLog { file, bytes }));
    }
}

fn diagnostic_stamp() -> String {
    let boot = std::env::var("NATIVE_METAL_BOOT_SESSION").unwrap_or_else(|_| "unknown".into());
    let build = option_env!("NMB_COMPONENT_ID").unwrap_or("host-working-tree");
    let uptime = metal2vulkan_runtime::stage_trace::now_nanos() / 1000;
    let time = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_micros());
    format!("boot={boot} build={build} runtime={} uptime_us={uptime} time_us={time}", env!("NMB_RUNTIME_ID"))
}

fn write_runtime_policy(device: &Device) {
    let Some(path) = POLICY_LOG.get() else { return; };
    let profile = device.compile_device();
    let text = format!("{}\npolicy={:#?}\nsubmit={}\nqueue-switch={}\nin-place={:#?}\ntiling-cost={}\nprofile={:#?}\n",
        diagnostic_stamp(), profile.policy(), device.submit_check_report(),
        device.queue_switch_check_report(), device.in_place_check_report(),
        device.tiling_cost_check_report(), profile.profile());
    let text: String = text.chars().take(64 * 1024).collect();
    let _ = std::fs::write(path, text);
}

fn note_encoder_timing(text: &str) {
    use std::io::Write;
    let Some(log) = TIMING_LOG.get() else { return; };
    let Ok(mut log) = log.lock() else { return; };
    let text: String = text.chars().take(4096).collect();
    let line = format!("{} {text}\n", diagnostic_stamp());
    if log.bytes + line.len() > TIMING_LOG_LIMIT {
        if log.file.set_len(0).is_err() { return; }
        log.bytes = 0;
    }
    if log.file.write_all(line.as_bytes()).is_ok() { log.bytes += line.len(); }
}

fn log_message(message: &DebugMessage) {
    static ENABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    static SEEN: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
    if !*ENABLED.get_or_init(|| std::env::var_os("NATIVE_METAL_WARNINGS").is_some()) {
        return;
    }
    let key = format!("{} {}", message.id_name, message.text.chars().take(48).collect::<String>());
    let Ok(mut seen) = SEEN.lock() else { return };
    if seen.len() >= 400 || seen.contains(&key) {
        return;
    }
    seen.push(key);
    eprintln!("native-metal message {} {:?}: [{}] {}", seen.len(), message.severity, message.id_name, message.text);
}

fn observe_message(message: &DebugMessage) {
    use std::sync::atomic::Ordering::Relaxed;
    if message.id_name == "metal2vulkan-encoder-times" {
        note_encoder_timing(&message.text);
        let raw = ENC_TIME_HOOK.load(std::sync::atomic::Ordering::Acquire);
        if raw != 0 {
            if let Ok(cs) = std::ffi::CString::new(message.text.as_str()) {
                // SAFETY: caller registered a valid C callback via nmb_set_encoder_times_hook.
                let cb: extern "C" fn(*const std::ffi::c_char) = unsafe { std::mem::transmute(raw) };
                cb(cs.as_ptr());
            }
        }
    }
    if message.id_name == "shadowed-texture" {
        note_shadow(&message.text);
    }
    if message.id_name == "metal2vulkan-pipeline-creation" {
        let made = millis_after(&message.text, " made in ");
        let us = made.or_else(|| millis_after(&message.text, " failed in ")).map_or(0, |ms| (ms * 1000.0) as u64);
        PIPELINE_MAKINGS[0].fetch_add(1, Relaxed);
        PIPELINE_MAKINGS[1].fetch_add(us, Relaxed);
        PIPELINE_MAKINGS[2].fetch_max(us, Relaxed);
        PIPELINE_MAKINGS[3].fetch_add(millis_after(&message.text, " after waiting ").map_or(0, |ms| (ms * 1000.0) as u64), Relaxed);
        if made.is_none() {
            PIPELINE_MAKINGS[4].fetch_add(1, Relaxed);
        }
        return;
    }
    log_message(message);
    if message.severity >= MessageSeverity::Warning {
        OTHER_MESSAGES[1].fetch_add(1, Relaxed);
        if let Ok(mut last) = LAST_WARNING.lock() {
            *last = message.text.chars().take(160).collect();
        }
        if let Ok(mut counts) = WARNING_COUNTS.lock() {
            let key = if message.id_name.is_empty() { "unnamed" } else { message.id_name.as_str() };
            if let Some(slot) = counts.get_mut(key) {
                *slot += 1;
            } else if counts.len() < 32 {
                counts.insert(key.to_owned(), 1);
            } else {
                *counts.entry("other".to_owned()).or_insert(0) += 1;
            }
        }
    } else {
        OTHER_MESSAGES[0].fetch_add(1, Relaxed);
    }
}

/// The translator source the runtime was built from (its pin and recorded patches, `build-native-metal-bridge.py`), which keys the shader
/// cache, as a C string.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_runtime_build() -> *const c_char {
    concat!(env!("NMB_RUNTIME_ID"), "\0").as_ptr().cast()
}

/// The sink's counts into the caller's ten words: pipeline makings (count, total us, longest us, waited us, failed), messages (info,
/// warning or worse), and the device's shader cache hits, misses and writes.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_work_stats(device: *const NmbDevice, out: *mut u64) -> bool {
    use std::sync::atomic::Ordering::Relaxed;
    guard(false, || {
        if out.is_null() {
            return Err("null stats".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        for (i, v) in PIPELINE_MAKINGS.iter().enumerate() {
            out[i] = v.load(Relaxed);
        }
        out[5] = OTHER_MESSAGES[0].load(Relaxed);
        out[6] = OTHER_MESSAGES[1].load(Relaxed);
        let cache = get(device)?.0.shader_cache_statistics();
        out[7] = cache.hits;
        out[8] = cache.misses;
        out[9] = cache.writes;
        Ok(true)
    })
}

/// The device's shader cache counts into the caller's 24 words (`nmb_device_shader_cache_detail` in the header): everything
/// `ShaderCacheStatistics` holds that tells whether the cache worked and why not.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_detail(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null stats".into());
        }
        // SAFETY: the header's 24 words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 24) };
        let c = get(device)?.0.shader_cache_statistics();
        let words = [
            c.hits,
            c.misses,
            c.function_hits,
            c.function_misses,
            c.driver_data_found,
            c.driver_data_unchanged,
            c.render_pipeline_hits,
            c.render_pipeline_misses,
            c.rejected,
            c.read_failures,
            c.writes,
            c.writes_queued,
            c.writes_on_thread,
            c.written_bytes,
            c.queued_hits,
            c.write_failures,
            c.evictions,
            c.driver_loads,
            c.driver_pipeline_hits,
            c.driver_pipeline_misses,
            c.driver_saves,
            c.driver_data_truncated,
            c.driver_data_mismatched,
        ];
        out.fill(0);
        out[..words.len()].copy_from_slice(&words);
        Ok(true)
    })
}

/// The device's texture copy counts into the caller's eight words: textures over host pages in place, of them linear images at Metal's
/// row pitch, host-page textures shadowed for their pitch and for no image the driver makes, textures given a shadow image, shadow
/// copies in and texels copied back, and host-page textures shadowed as render targets.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_texture_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.host_textures_in_place, w.pitched_host_images, w.host_texture_shadows_refused_pitch,
                              w.host_texture_shadows_refused_image, w.shadowed_textures, w.shadow_copies, w.shadow_texels_copied_back,
                              w.host_texture_shadows_render_target]);
        Ok(true)
    })
}

/// Extended shadow diagnostics into the caller's eight words: host-page textures shadowed for rows, placement, or exact policy,
/// lazy shadows left unmade and made at use, shadow attachment passes, and standing copy-in skips vs checks.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_texture_counts_ext(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[
            w.host_texture_shadows_refused_rows,
            w.host_texture_shadows_refused_placement,
            w.host_texture_shadows_exact,
            w.shadows_left_unmade,
            w.shadows_made_at_use,
            w.shadow_attachment_passes,
            w.shadow_copies_in_skipped_by_standing,
            w.shadow_copies_in_against_standing,
        ]);
        Ok(true)
    })
}

/// Rotated pass-run and host-image placement diagnostics into the caller's seventeen words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pass_run_counts(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's seventeen words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 17) };
        out.copy_from_slice(&metal2vulkan_runtime::pass_run_diagnostics());
        Ok(true)
    })
}

/// Rotated pass-run causal breakdown into the caller's twelve words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pass_run_cause_counts(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's twelve words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 12) };
        out.copy_from_slice(&metal2vulkan_runtime::pass_run_cause_diagnostics());
        Ok(true)
    })
}

/// Phase 3 3040x1904 renderArea crop diagnostics into the caller's six words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pta_crop_stats(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's six words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 6) };
        out.copy_from_slice(&metal2vulkan_runtime::pta_crop_stats());
        Ok(true)
    })
}

/// The warm pass and where work ran, into the caller's eight words: records warmed, failed and unread, driver bytes the pass added; scheduler
/// passes and batches submitted on the committing thread; render log waits, and encoder ends the lowering thread lowered.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_flow_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let device = &get(device)?.0;
        let (warm, w) = (device.warm_statistics(), device.work_counts());
        out.copy_from_slice(&[warm.records_warmed, warm.records_failed, warm.records_unread, warm.pipeline_bytes,
                              w.scheduler_passes_at_commit, w.batches_submitted_at_commit, w.render_log_waits, w.render_log_ends_by_thread]);
        Ok(true)
    })
}

/// Submission grouping, command-pool reuse, in-place passes and commit costs, into the header's fifteen words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_fast_path_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's fifteen writable words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 15) };
        let device = &get(device)?.0;
        static SNAPSHOTS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        if POLICY_LOG.get().is_some() && SNAPSHOTS.fetch_add(1, std::sync::atomic::Ordering::Relaxed) % 32 == 0 {
            write_runtime_policy(device);
        }
        let w = device.work_counts();
        out.copy_from_slice(&[w.grouped_submissions, w.batches_grouped, w.command_pools_made,
                              w.spare_command_pools_taken, w.linear_passes_in_place, w.linear_passes_through_copies,
                              w.region_pipelines_evicted, w.commit_calls, w.commit_nanos / 1000,
                              w.commit_lowering_nanos / 1000, w.commit_recording_nanos / 1000,
                              w.commit_pipeline_wait_nanos / 1000, w.commit_lock_wait_nanos / 1000,
                              w.commit_pass_nanos / 1000, w.commit_submit_nanos / 1000]);
        Ok(true)
    })
}

/// Where render passes cost the GPU more than Metal's single pass in tile memory, into the caller's ten words: passes begun as
/// instances, passes split inline, then instance splits for a barrier, tile memory, a memoryless write and a pending pipeline, stand-ins
/// made and their bytes, and stand-in copies made and those made at draws.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pass_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.render_passes_begun_instances, w.inline_passes_split, w.instance_splits_barrier,
                              w.instance_splits_tile_memory, w.instance_splits_memoryless_write, w.instance_splits_pending_pipeline,
                              w.stand_ins_made, w.stand_in_bytes, w.stand_in_copies_made, w.stand_in_copies_made_at_draws]);
        Ok(true)
    })
}

/// Memoryless colors' backings (the BK row): pooled backings made, taken, taken while another command buffer that took them had not
/// completed, kept backings made; then passes whose first instance opened inline, passes not opened inline for a memoryless color
/// and for a memoryless color their first draw wrote, and
/// instance splits at a later draw that wrote one (a split pass renders its memoryless colors in ordinary memory from then on).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_backing_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.pooled_backings_made, w.pooled_backings_taken, w.pooled_backings_taken_in_flight, w.kept_backings_made,
                              w.inline_passes, w.passes_not_inline_memoryless, w.passes_not_inline_memoryless_writes,
                              w.instance_splits_memoryless_write]);
        Ok(true)
    })
}

/// The heap set pools (the texture and sampler tables' descriptor pools) the runtime made so far, into the caller's three words:
/// how many, the bytes of their descriptors (an estimate at Turnip's descriptor sizes), and the largest one's bytes.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_set_pool_stats(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's three words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 3) };
        out.copy_from_slice(&metal2vulkan_runtime::heap_set_pool_stats());
        Ok(true)
    })
}

/// Where the runtime's device memory is, into the caller's ten words: bytes of its pooled blocks with a placement and of those the
/// bytes placed, of its empty kept pooled blocks, of its dedicated blocks (GPU pools, large resources) and of its host imports; then
/// the bytes it allocated so far, its live pooled and dedicated block counts, and the GPU pool blocks made and released.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_memory_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's ten words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 10) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.pooled_memory_bytes_live, w.pooled_memory_bytes_used, w.empty_memory_bytes_live,
                              w.dedicated_memory_bytes_live, w.imported_memory_bytes_live, w.device_memory_allocated,
                              w.memory_blocks_live, w.dedicated_memory_blocks_live, w.gpu_pool_blocks_made, w.gpu_pool_blocks_released]);
        Ok(true)
    })
}

/// The runtime's live blocks of its own device memory by what holds them and by size, into the caller's 48 words:
/// seven size classes each (at most 16, 32, 40, 48, 56 and 64 MiB, and larger) of the pooled blocks with a placement, the pooled
/// blocks kept empty, the spare image blocks, the dedicated blocks of an image and those of a buffer; then the bytes of the spare
/// blocks and of the dedicated blocks of images and of buffers; then, of the blocks of a lazily allocated memory type, those with a
/// placement and those kept without one, each as blocks, bytes, blocks the driver committed and bytes it committed; then the blocks
/// and bytes of buffers' own imported pages.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_memory_kinds(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's 48 words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 48) };
        let k = get(device)?.0.memory_kinds();
        let classes = [k.pooled, k.empty, k.spare, k.dedicated_images, k.dedicated_buffers];
        for (words, counts) in out.chunks_mut(metal2vulkan_runtime::MEMORY_KIND_CLASSES).zip(classes) {
            words.copy_from_slice(&counts);
        }
        out[35..38].copy_from_slice(&[k.spare_bytes, k.dedicated_image_bytes, k.dedicated_buffer_bytes]);
        out[38..42].copy_from_slice(&k.lazy);
        out[42..46].copy_from_slice(&k.lazy_kept);
        out[46..48].copy_from_slice(&k.own_pages);
        Ok(true)
    })
}

/// The driver pipelines the runtime made, into the caller's eight words: `VkPipeline`s its pipeline states' variants made, of them
/// those made at a state's creation and how many of those a draw or dispatch took, those a host step made at a draw or dispatch,
/// the nanoseconds its graphics and its compute pipeline makings spent inside the driver, the functions translated and the shader
/// modules made. Counters the runtime keeps at all times: the creation log need not be on.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pipeline_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's eight words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 8) };
        let w = get(device)?.0.work_counts();
        out.copy_from_slice(&[w.variant_pipelines_made, w.creation_pipelines_made, w.creation_pipelines_drawn, w.host_step_pipelines_made,
                              w.render_pipeline_create_nanos, w.compute_pipeline_create_nanos, w.functions_translated, w.shader_modules_made]);
        Ok(true)
    })
}

/// The runtime's command buffer stages (bridge patch 0022, `stage_trace.rs`) from sequence `from` on, at most `max` records of
/// {u64 host uptime ns, u64 id, u32 sequence, u16 stage, u16 arg}: how many were written; `*next` the sequence to ask for next.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_stage_ring_read(from: u64, out: *mut metal2vulkan_runtime::stage_trace::StageRecord, max: usize,
                                      next: *mut u64) -> usize {
    if out.is_null() || next.is_null() {
        return 0;
    }
    // SAFETY: the caller's `max` records and its word.
    let records = unsafe { std::slice::from_raw_parts_mut(out, max) };
    let (count, following) = metal2vulkan_runtime::stage_trace::read(from, records);
    unsafe { *next = following };
    count
}

/// Name the read-only system cache layer for the device opened after this call (bridge patch 0036): the directory at `root`, read
/// only where it, every directory on the way to an entry and the entry are owned by one of the `count` user ids at `owners` and
/// not writable by group or others, and never through a link. False with the reason in `nmb_last_error` where the directory fails
/// that test; no layer is named then. A null `root` names none.
///
/// # Safety
/// `root` is null or a C string; `owners` points at `count` user ids.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_system_cache_open(root: *const c_char, owners: *const u32, count: usize) -> bool {
    guard(false, || {
        metal2vulkan_runtime::set_system_layer(None);
        if root.is_null() {
            return Ok(true);
        }
        if owners.is_null() || count == 0 {
            return Err("system cache: no owner".into());
        }
        // SAFETY: the caller's contract.
        let (root, owners) = unsafe { (CStr::from_ptr(root), std::slice::from_raw_parts(owners, count)) };
        let layer = metal2vulkan_runtime::SystemLayer::open(&PathBuf::from(root.to_string_lossy().into_owned()), owners)
            .map_err(|why| format!("system cache: {why}"))?;
        metal2vulkan_runtime::set_system_layer(Some(std::sync::Arc::new(layer)));
        Ok(true)
    })
}

/// Whether the cache directory of the device opened after this call makes its directories and entries readable by everyone
/// (0755, 0644) instead of by their owner alone: the directory of the process that fills the system layer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_cache_readable_by_all(on: bool) {
    metal2vulkan_runtime::set_cache_readable_by_all(on);
}

/// The system layer's counts into the caller's four words: entries read from it and accepted, entries whose contents were refused,
/// levels refused for their kind, owner or mode, and the accepted entries' bytes. False without a layer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_system_cache_counts(out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        let Some(layer) = metal2vulkan_runtime::system_layer() else {
            return Ok(false);
        };
        let c = layer.counts();
        // SAFETY: the header's four words.
        unsafe { std::slice::from_raw_parts_mut(out, 4) }.copy_from_slice(&[c.accepted, c.rejected, c.refused, c.accepted_bytes]);
        Ok(true)
    })
}

/// The bytes of the file at `relative` under the system layer, read by the layer's rules, at most `limit`: a block of `malloc`
/// the caller frees, its length in `length`; null where there is no layer or the file is absent, refused or longer. The caller
/// checks the contents and reports the verdict (`nmb_system_cache_verdict`).
///
/// # Safety
/// `relative` is a C string and `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_system_cache_read(relative: *const c_char, limit: u64, length: *mut usize) -> *mut u8 {
    guard(std::ptr::null_mut(), || {
        if relative.is_null() || length.is_null() {
            return Err("system cache read: null argument".into());
        }
        let Some(layer) = metal2vulkan_runtime::system_layer() else {
            return Ok(std::ptr::null_mut());
        };
        // SAFETY: the caller's contract.
        let relative = unsafe { CStr::from_ptr(relative) }.to_string_lossy().into_owned();
        let Some(bytes) = layer.read(std::path::Path::new(&relative), limit) else {
            return Ok(std::ptr::null_mut());
        };
        // SAFETY: a block of the bytes' length (at least one byte), filled from them; `length` is writable.
        unsafe {
            let block = libc::malloc(bytes.len().max(1)).cast::<u8>();
            if block.is_null() {
                return Err("system cache read: no memory".into());
            }
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), block, bytes.len());
            *length = bytes.len();
            Ok(block)
        }
    })
}

/// Count what the caller made of `bytes` bytes `nmb_system_cache_read` gave: accepted, or refused by its own check.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_system_cache_verdict(accepted: bool, bytes: u64) {
    if let Some(layer) = metal2vulkan_runtime::system_layer() {
        if accepted {
            layer.accepted(bytes);
        } else {
            layer.rejected();
        }
    }
}

/// Free the runtime's spare dedicated blocks and kept empty pooled blocks (bridge patch 0021), as Metal gives its resource cache's
/// memory back when the system reports memory pressure: how many blocks went.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release_kept_memory(device: *const NmbDevice) -> usize {
    guard(0, || Ok(get(device)?.0.release_kept_memory()))
}

/// Discard the device's resources that are Volatile or Empty and idle (NativeMetalPurge.rs): `cause` 0 for the system's memory
/// pressure signal, which takes every such resource, 1 for the age timer, which takes those idle for `idle_ms`. The bytes discarded.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge(device: *const NmbDevice, cause: u32, idle_ms: u64) -> u64 {
    guard(0, || {
        let cause = match cause {
            0 => Cause::Pressure,
            1 => Cause::Age,
            _ => return Err(format!("purge cause {cause}")),
        };
        Ok(get(device)?.3.sweep(cause, Duration::from_millis(idle_ms)))
    })
}

/// How many of the device's resources a later sweep may still discard: Volatile or Empty with memory, in use or not idle long enough.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge_pending(device: *const NmbDevice) -> u64 {
    guard(0, || Ok(get(device)?.3.pending() as u64))
}

/// The age an idle Volatile or Empty resource is discarded at, in milliseconds: the runtime's spare block age.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_purge_age_ms() -> u64 {
    Purge::age().as_millis() as u64
}

/// What the device discarded and placed again, into the caller's sixteen words (`Purge::counts`).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_purge_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's sixteen words.
        get(device)?.3.counts(unsafe { std::slice::from_raw_parts_mut(out, 16) });
        Ok(true)
    })
}

/// A command buffer names the buffer from now until `nmb_buffer_unhold`: it is not discarded meanwhile. Called before the command
/// that names it is encoded. True where the buffer is discarded now: its caller names it without having set it NonVolatile first.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_hold(buffer: *const NmbBuffer) -> bool {
    guard(false, || Ok(get(buffer)?.0.hold()))
}

/// The command buffer that held the buffer completed, or went without a commit.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_unhold(buffer: *const NmbBuffer) {
    guard((), || Ok(get(buffer)?.0.unhold()))
}

/// `nmb_buffer_hold` for a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_hold(texture: *const NmbTexture) -> bool {
    guard(false, || Ok(get(texture)?.0.hold()))
}

/// `nmb_buffer_unhold` for a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_unhold(texture: *const NmbTexture) {
    guard((), || Ok(get(texture)?.0.unhold()))
}

/// The call stacks that allocated device memory of 4 MiB or more (bridge patch 0020), most bytes first, into the caller's `max` records
/// of twelve words: bytes, allocations, then ten return addresses (0 past the stack's end). Returns the records written.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_allocation_sites(out: *mut u64, max: usize) -> usize {
    if out.is_null() {
        return 0;
    }
    let sites = metal2vulkan_runtime::allocation_sites();
    let count = sites.len().min(max);
    // SAFETY: the caller's `max` records of twelve words.
    let out = unsafe { std::slice::from_raw_parts_mut(out, count * 12) };
    for (record, site) in out.chunks_mut(12).zip(&sites) {
        record[0] = site.bytes;
        record[1] = site.count;
        for (word, frame) in record[2..].iter_mut().zip(site.frames) {
            *word = frame as u64;
        }
    }
    count
}

/// Separate artifact and driver-record counters, mirroring the C ABI.
#[repr(C)]
pub struct NmbShaderCacheStats {
    pub hits: u64,
    pub misses: u64,
    pub rejected: u64,
    pub read_failures: u64,
    pub writes: u64,
    pub write_failures: u64,
    pub evictions: u64,
    pub driver_loads: u64,
    pub driver_hits: u64,
    pub driver_misses: u64,
    pub driver_saves: u64,
    pub driver_truncated: u64,
    pub driver_mismatched: u64,
    pub driver_unchanged: u64,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_stats(device: *const NmbDevice, out: *mut NmbShaderCacheStats) -> bool {
    guard(false, || {
        let out = get_mut(out)?;
        let stats = get(device)?.0.shader_cache_statistics();
        *out = NmbShaderCacheStats {
            hits: stats.hits, misses: stats.misses, rejected: stats.rejected,
            read_failures: stats.read_failures, writes: stats.writes, write_failures: stats.write_failures, evictions: stats.evictions,
            driver_loads: stats.driver_loads, driver_hits: stats.driver_pipeline_hits, driver_misses: stats.driver_pipeline_misses,
            driver_saves: stats.driver_saves, driver_truncated: stats.driver_data_truncated,
            driver_mismatched: stats.driver_data_mismatched, driver_unchanged: stats.driver_data_unchanged,
        };
        Ok(true)
    })
}

/// The last warning the device's sink received, as a C string; returns its length.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_warning(out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(&LAST_WARNING.lock().map(|s| s.clone()).unwrap_or_default(), out, size)))
}

/// Top warning counts by `id_name` (up to 4, descending), as a C string; returns its length.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_warning_summary(out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let mut items: Vec<(String, u64)> = WARNING_COUNTS
            .lock()
            .map(|m| m.iter().map(|(k, &v)| (k.clone(), v)).collect())
            .unwrap_or_default();
        items.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
        let summary = items
            .into_iter()
            .take(4)
            .map(|(k, v)| {
                let short = k
                    .strip_prefix("metal2vulkan-degrade-")
                    .or_else(|| k.strip_prefix("metal2vulkan-"))
                    .unwrap_or(&k);
                format!("{short}={v}")
            })
            .collect::<Vec<_>>()
            .join(" ");
        Ok(copy_out(&summary, out, size))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release(device: *mut NmbDevice) {
    release(device)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(get(device)?.0.name(), out, size)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_buffer_length(device: *const NmbDevice) -> u64 {
    guard(0, || Ok(get(device)?.0.properties().max_buffer_length))
}

/// `maxThreadsPerThreadgroup` into the caller's three words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_threads_per_threadgroup(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null size".into());
        }
        let s = get(device)?.0.properties().max_threads_per_threadgroup;
        // SAFETY: the header's three words.
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&[s.width, s.height, s.depth]);
        Ok(true)
    })
}

/// The device selectors `nmb_device_answer` takes beyond Apple's private counts and flags: the selector and its kind
/// (the header's NMB_ANSWER_* values).
const PUBLIC_ANSWERS: &[(&str, u32)] = &[
    ("maxThreadgroupMemoryLength", 0),
    ("argumentBuffersSupport", 0),
    ("maxArgumentBufferSamplerCount", 0),
    ("readWriteTextureSupport", 0),
    ("maxColorAttachments", 0),
    ("minConstantBufferAlignmentBytes", 0),
    ("deviceLinearReadOnlyTextureAlignmentBytes", 0),
    ("areRasterOrderGroupsSupported", 1),
    ("supportsRasterOrderGroups", 1),
    ("isDepth24Stencil8PixelFormatSupported", 1),
    ("areProgrammableSamplePositionsSupported", 1),
    ("supports32BitFloatFiltering", 1),
    ("supports32BitMSAA", 1),
    ("supportsBCTextureCompression", 1),
    ("supportsPullModelInterpolation", 1),
    ("supportsQueryTextureLOD", 1),
    ("supportsShaderBarycentricCoordinates", 1),
    ("areBarycentricCoordsSupported", 1),
    ("supportsDynamicLibraries", 1),
    ("supportsRenderDynamicLibraries", 1),
    ("supportsFunctionPointers", 1),
    ("supportsFunctionPointersFromRender", 1),
    ("supportsMemorylessRenderTargets", 1),
    ("supportsSamplerReductionMode", 1),
    ("supportsYCBCRFormats12", 1),
    ("supportsYCBCRPackedFormats12", 1),
    ("supportsSIMDGroup", 1),
    ("minimumLinearTextureAlignmentForPixelFormat:", 2),
    ("supportsTextureSampleCount:", 3),
    ("supportsVertexAmplificationCount:", 3),
    ("supportsRasterizationRateMapWithLayerCount:", 3),
    ("supportsFamily:", 3),
    ("supportsPrimitiveType:", 3),
    ("supportsTextureWriteRoundingMode:", 3),
];

/// Every selector `nmb_device_answer` takes, with its kind, as C strings.
fn answer_selectors() -> &'static [(std::ffi::CString, u32)] {
    static ALL: std::sync::OnceLock<Vec<(std::ffi::CString, u32)>> = std::sync::OnceLock::new();
    ALL.get_or_init(|| {
        let counts = PrivateCount::ALL.into_iter().map(|c| (c.selector(), 0));
        let flags = PrivateFlag::ALL.into_iter().map(|f| (f.selector(), 1));
        counts
            .chain(flags)
            .chain(PUBLIC_ANSWERS.iter().copied())
            .map(|(s, kind)| (std::ffi::CString::new(s).expect("selector"), kind))
            .collect()
    })
}

/// The selector at `index` of the ones `nmb_device_answer` takes and its kind; null past the last.
///
/// # Safety
/// `kind` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer_selector(index: usize, kind: *mut u32) -> *const c_char {
    let Some((selector, k)) = answer_selectors().get(index) else { return std::ptr::null() };
    // SAFETY: the caller's contract.
    if let Some(kind) = unsafe { kind.as_mut() } {
        *kind = *k;
    }
    selector.as_ptr()
}

/// The GPU families of the target hardware (iPad7,1, A10X: MTLGPUFamilyApple3 and the families below it), which the target OS was built
/// against and which `supportsFamily:` answers true even where rows of Apple's tables are not exact here. The OS takes its only working path
/// through them: Core Image's Metal context needs Apple2 (`CIMetalDeviceIsSupported`), and without it falls back to an OpenGL ES context
/// this device has none of (iconservicesagent crashed in `CI::GLContext::init`, int-155); QuartzCore splits a frame into command buffers of
/// 128 draws where Apple3 is false (`MetalContext::flush`). Each waived row stays the runtime's own refusal where it is used, and
/// `nmb_device_family_waivers` names them for the journal.
/// True where `NATIVE_METAL_TILE=1` (the boot argument `metal-tile=1`): the private flag `supportsTileShaders` answers yes and
/// `supportsFamily:` also answers Apple4, the family whose rows are imageblocks and tile shaders, so a client that has a tile
/// path takes it. Off by default: the runtime runs a tile dispatch as a compute dispatch between two instances of the pass, with
/// the attachments copied to a scratch image and back, where the GPU's own tile memory cannot be reached; a client's path without
/// tile shaders draws the same at reduced sizes. What the path costs here is not measured.
fn tile_shaders_offered() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("NATIVE_METAL_TILE").is_some_and(|value| value == "1"))
}

/// The GPU families advertised globally by `supportsFamily:` (Apple1..Apple5, Common1..Common3):
/// Turnip on Adreno 830 meets the core hardware limits and Tier 1 capabilities across these families,
/// while keeping `supportsTileShaders = NO` unless `metal-tile=1` (`tile_shaders_offered`). Waived
/// rows stay the runtime's own refusal where used and are reported by `nmb_device_family_waivers`.
const TARGET_FAMILIES: [GpuFamily; 8] = [
    GpuFamily::Apple1,
    GpuFamily::Apple2,
    GpuFamily::Apple3,
    GpuFamily::Apple4,
    GpuFamily::Apple5,
    GpuFamily::Common1,
    GpuFamily::Common2,
    GpuFamily::Common3,
];

/// The rows of Apple's tables the device does not meet in the target families `supportsFamily:` answers true (`TARGET_FAMILIES`), one
/// family per line ("Apple2 4: <row> ..."), into `out` (NUL-terminated); the length the whole text needs.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_family_waivers(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let d = &get(device)?.0;
        let mut text = String::new();
        for family in TARGET_FAMILIES {
            let blockers = d.family_blockers(family);
            text += &format!("{family:?} {}:", blockers.len());
            for r in &blockers {
                text += &format!(" {}", r.row.label());
                if let FamilyRow::Format(_, capability) = r.row {
                    text += &format!("/{capability:?}");
                }
                text += ";";
            }
            text.push('\n');
        }
        if !out.is_null() && size > 0 {
            let n = text.len().min(size - 1);
            // SAFETY: `out` holds `size` bytes (the caller's contract).
            unsafe {
                std::ptr::copy_nonoverlapping(text.as_ptr(), out.cast::<u8>(), n);
                *out.add(n) = 0;
            }
        }
        Ok(text.len())
    })
}

fn device_answer(device: &NmbDevice, selector: &str, arg: u64) -> Result<u64, String> {
    let d = &device.0;
    let p = d.properties();
    let none = || format!("the device has no answer for {selector}");
    if let Some(c) = PrivateCount::ALL.into_iter().find(|c| c.selector() == selector) {
        return device.private().count(c).value().ok_or_else(none);
    }
    if let Some(f) = PrivateFlag::ALL.into_iter().find(|f| f.selector() == selector) {
        // QuartzCore's render context reads `supportsTileShaders` once (its tile downsample and blur paths); the runtime answers no
        // because it refuses part of Metal's tile shading. `metal-tile=1` answers yes, to measure what the path costs here.
        if f == PrivateFlag::SupportsTileShaders && tile_shaders_offered() {
            return Ok(1);
        }
        return device.private().flag(f).value().map(u64::from).ok_or_else(none);
    }
    let gap = |r: Result<bool, metal2vulkan_runtime::RuntimeGap>| r.map(u64::from).map_err(|g| format!("{selector}: {g:?}"));
    let format_supported = |f: PixelFormat| d.pixel_format_capabilities(f) != metal2vulkan_runtime::FormatCapabilities::NONE;
    let feature_supported = |r: FeatureRow| {
        d.family_rows(GpuFamily::Apple9)
            .iter()
            .any(|a| a.row == FamilyRow::Feature(r) && !a.state.blocks())
    };
    Ok(match selector {
        "maxThreadgroupMemoryLength" => p.max_threadgroup_memory_length,
        "argumentBuffersSupport" => p.argument_buffers_support.as_raw() as u64,
        "maxArgumentBufferSamplerCount" => p.max_argument_buffer_sampler_count,
        "readWriteTextureSupport" => p.read_write_texture_support.as_raw() as u64,
        // The runtime's pass takes MAX_COLOR_ATTACHMENTS; the device's Vulkan limits bound what a pipeline links.
        "maxColorAttachments" => {
            let l = &p.description.limits;
            (MAX_COLOR_ATTACHMENTS as u64).min(l.max_color_attachments.min(l.max_fragment_output_attachments) as u64)
        }
        // The runtime binds a buffer at any offset within it (render.rs, setVertexBuffer); 4 is a scalar's alignment, which the shader's
        // own loads need.
        "minConstantBufferAlignmentBytes" => 4,
        "deviceLinearReadOnlyTextureAlignmentBytes" => {
            device.private().count(PrivateCount::DeviceLinearTextureAlignmentBytes).value().ok_or_else(none)?
        }
        "areRasterOrderGroupsSupported" | "supportsRasterOrderGroups" => gap(p.are_raster_order_groups_supported())?,
        "isDepth24Stencil8PixelFormatSupported" => gap(p.is_depth24_stencil8_pixel_format_supported())?,
        "areProgrammableSamplePositionsSupported" => gap(p.are_programmable_sample_positions_supported())?,
        "supports32BitFloatFiltering" => p.supports_32bit_float_filtering as u64,
        "supports32BitMSAA" => d.supports_32bit_msaa() as u64,
        "supportsBCTextureCompression" => feature_supported(FeatureRow::BcPixelFormats) as u64,
        "supportsPullModelInterpolation" => gap(p.supports_pull_model_interpolation())?,
        "supportsQueryTextureLOD" => feature_supported(FeatureRow::QueryTextureLod) as u64,
        "supportsShaderBarycentricCoordinates" | "areBarycentricCoordsSupported" => {
            feature_supported(FeatureRow::BarycentricCoordinates) as u64
        }
        "supportsDynamicLibraries" => feature_supported(FeatureRow::ComputeDynamicLibraries) as u64,
        "supportsRenderDynamicLibraries" => feature_supported(FeatureRow::RenderDynamicLibraries) as u64,
        "supportsFunctionPointers" => feature_supported(FeatureRow::FunctionPointersCompute) as u64,
        "supportsFunctionPointersFromRender" => feature_supported(FeatureRow::FunctionPointersRender) as u64,
        // A Memoryless texture is a transient render attachment (texture.rs), which every device makes.
        "supportsMemorylessRenderTargets" => 1,
        "supportsSamplerReductionMode" => gap(p.supports_sampler_reduction_mode())?,
        // Apple's SIMD-group functions: the family's SIMD-scoped barrier and permute rows are exact on the device.
        "supportsSIMDGroup" => {
            let rows = d.family_rows(GpuFamily::Apple9);
            let exact = |r: FeatureRow| rows.iter().any(|a| a.row == FamilyRow::Feature(r) && a.state == RowState::Exact);
            (exact(FeatureRow::SimdBarrier) && exact(FeatureRow::SimdPermute)) as u64
        }
        "supportsYCBCRFormats12" => format_supported(PixelFormat::YCBCR124202P) as u64,
        "supportsYCBCRPackedFormats12" => format_supported(PixelFormat::YCBCR124202PPACKED) as u64,
        "minimumLinearTextureAlignmentForPixelFormat:" => d
            .minimum_linear_texture_alignment_for_pixel_format(raw::<PixelFormat>(arg, "pixel format")?)
            .map_err(e("minimum linear texture alignment"))?,
        "supportsTextureSampleCount:" => gap(p.supports_texture_sample_count(arg))?,
        "supportsVertexAmplificationCount:" => gap(p.supports_vertex_amplification_count(arg))?,
        "supportsRasterizationRateMapWithLayerCount:" => gap(p.supports_rasterization_rate_map_with_layer_count(arg))?,
        "supportsFamily:" => {
            (d.supports_family(arg as i64)
                || TARGET_FAMILIES.iter().any(|f| f.raw() == arg as i64)) as u64
        }
        "supportsPrimitiveType:" => p.supports_primitive_type(arg) as u64,
        "supportsTextureWriteRoundingMode:" => p.supports_texture_write_rounding_mode(arg) as u64,
        _ => return Err(format!("{selector} is not a device query of the bridge")),
    })
}

/// The runtime's answer on the device to `selector` (one `nmb_device_answer_selector` lists), with `arg` for a selector that takes one.
/// False, with the reason, where the device has no answer of its own.
///
/// # Safety
/// `selector` is a C string; `out` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer(device: *const NmbDevice, selector: *const c_char, arg: u64, out: *mut u64) -> bool {
    guard(false, || {
        if selector.is_null() || out.is_null() {
            return Err("null selector or answer".into());
        }
        // SAFETY: the caller's contract.
        let selector = unsafe { CStr::from_ptr(selector) }.to_str().map_err(e("selector"))?;
        let answer = device_answer(get(device)?, selector, arg)?;
        // SAFETY: as above.
        unsafe { *out = answer };
        Ok(true)
    })
}

/// `requiredLinearTextureBytesPerRowForDescriptor:` (Apple SPI): a row of `width` texels of `format` rounded up to the format's
/// linear alignment, from the runtime's format description; 0, with the reason, for a format no buffer can back.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_linear_bytes_per_row(device: *const NmbDevice, format: u64, width: u64) -> u64 {
    guard(0, || {
        let d = &get(device)?.0;
        let alignment = d
            .minimum_linear_texture_alignment_for_pixel_format(raw::<PixelFormat>(format, "pixel format")?)
            .map_err(e("linear texture"))?;
        let info = d.pixel_format_info(format);
        // Flags bit 0x400: a format of blocks, which the alignment query has refused already.
        if info.flags & 0x400 != 0 || info.words[0] == 0 {
            return Err(format!("pixel format {format} has no texel size"));
        }
        Ok((width * info.words[0]).div_ceil(alignment) * alignment)
    })
}

/// `vendorName`: the Vulkan device's PCI vendor, named where the ID is a known GPU vendor's, else the ID itself.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_vendor_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let id = get(device)?.0.properties().vendor_id;
        let name = match id {
            0x5143 => "Qualcomm".to_string(),
            0x106b => "Apple".to_string(),
            0x10de => "NVIDIA".to_string(),
            0x1002 => "AMD".to_string(),
            0x8086 => "Intel".to_string(),
            0x13b5 => "ARM".to_string(),
            _ => format!("0x{id:04x}"),
        };
        Ok(copy_out(&name, out, size))
    })
}

// ---- buffers ----

/// A buffer: the runtime's, behind what keeps its purgeable state (NativeMetalPurge.rs), and whether it has a CPU pointer.
pub struct NmbBuffer(Resource<Buffer>, bool);

impl NmbBuffer {
    fn of(buffer: Resource<Buffer>) -> Result<NmbBuffer, String> {
        let cpu = buffer.live()?.contents().is_some();
        Ok(NmbBuffer(buffer, cpu))
    }
}

/// # Safety
/// `bytes` is null or holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new(device: *mut NmbDevice, length: u64, options_word: u64, bytes: *const c_void) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        let options = options(options_word)?;
        let buffer = if bytes.is_null() {
            device.0.new_buffer(length, options)
        } else {
            // SAFETY: the caller's contract.
            let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length as usize) };
            device.0.new_buffer_with_bytes(bytes, options)
        };
        Ok(boxed(NmbBuffer::of(Resource::kept(&device.3, buffer.map_err(e("buffer"))?, (length, options)))?))
    })
}

/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until the buffer is released.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64)
                                                -> *mut NmbBuffer {
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options_word, None) }
}

/// The C side of a no-copy deallocator: `release(context, pointer, length)`.
pub type NmbRelease = unsafe extern "C" fn(*mut c_void, *mut c_void, u64);

struct ReleaseContext(*mut c_void);
// SAFETY: the caller hands the context over for a call on any thread (Metal's deallocator contract).
unsafe impl Send for ReleaseContext {}

/// `nmb_buffer_new_no_copy` with Metal's deallocator: `release` runs once, on any thread, when the runtime frees its import of the pages
/// (the last buffer over them and every command buffer using them are gone), so the pages stay pinned until then and are never unmapped
/// under the GPU. A refused call never runs it: the caller still owns `context`.
///
/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until `release` runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy_releasing(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64,
                                                          release: Option<NmbRelease>, context: *mut c_void) -> *mut NmbBuffer {
    let deallocator = release.map(|release| {
        let context = ReleaseContext(context);
        Box::new(move |pointer: NonNull<u8>, length: u64| {
            let context = context;
            // SAFETY: the caller's contract.
            unsafe { release(context.0, pointer.as_ptr() as *mut c_void, length) }
        }) as Deallocator
    });
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options_word, deallocator) }
}

/// The pages each no-copy range had when a buffer was last made over exactly it (`pages_identity`), under the device's no-copy gate.
/// The runtime puts a no-copy buffer over exactly the bytes a live one was made over in that one's import, so over the pages that
/// were there then (`host_aliases.rs`); Metal wires the pages at the address when it makes each buffer. CoreAnimation's render
/// server maps a client's new shared memory (and IOSurfaces) where an earlier one was while its no-copy buffers still live in its
/// caches: the GPU drew the earlier pages, another text mask in a label's place (GFXBench's test list; Metal Check case 40).
#[derive(Default)]
pub struct NoCopyPages {
    // Keep the identity of a range after pinning, including when it had no
    // readable identity. A later contained view may keep this import alive.
    seen: std::collections::HashMap<(u64, u64), Option<PageMap>>,
}

const NO_COPY_RANGES_NOTED: usize = 8192;
/// Ranges checked, and ranges whose pages had changed (reported to the runtime as remapped).
static NO_COPY_REMAPS: [std::sync::atomic::AtomicU64; 2] = [const { std::sync::atomic::AtomicU64::new(0) }; 2];

#[derive(Clone, Copy)]
struct PageSpan {
    start: u64,
    end: u64,
    object: u64,
    offset: u64,
}

struct PageMap {
    first: PageSpan,
    tail: Vec<PageSpan>,
}

impl PageMap {
    fn spans(&self) -> impl Iterator<Item = &PageSpan> {
        std::iter::once(&self.first).chain(&self.tail)
    }

    /// Compare only the overlapping pages. VM entries may split or coalesce
    /// without changing their objects and offsets.
    fn first_difference(&self, old: &Self, mut at: u64, end: u64) -> Option<u64> {
        let start = at;
        let mut before = old.spans().skip_while(|span| span.end <= start).peekable();
        let mut after = self.spans().skip_while(|span| span.end <= start).peekable();
        while at < end {
            let (Some(a), Some(b)) = (before.peek(), after.peek()) else {
                return Some(at);
            };
            if a.start > at || b.start > at || a.object != b.object ||
                a.offset.checked_add(at - a.start) != b.offset.checked_add(at - b.start) {
                return Some(at);
            }
            let (a_end, b_end) = (a.end, b.end);
            at = a_end.min(b_end);
            if at == a_end {
                before.next();
            }
            if at == b_end {
                after.next();
            }
        }
        None
    }
}

#[cfg(target_vendor = "apple")]
fn page_size() -> u64 {
    static PAGE_SIZE: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    unsafe extern "C" {
        fn getpagesize() -> i32;
    }
    // SAFETY: has no arguments and returns the task's Mach VM granule.
    *PAGE_SIZE.get_or_init(|| unsafe { getpagesize() } as u64)
}

#[cfg(not(target_vendor = "apple"))]
fn page_size() -> u64 {
    1
}

fn page_window((start, length): (u64, u64)) -> (u64, u64) {
    let page = page_size();
    (start - start % page, start.saturating_add(length).div_ceil(page).saturating_mul(page))
}

#[cfg(target_vendor = "apple")]
fn pages_identity((start, end): (u64, u64)) -> Option<PageMap> {
    // mach/vm_region.h: VM_REGION_SUBMAP_INFO_V2_COUNT_64, packed to 4.
    #[repr(C, packed(4))]
    #[derive(Default)]
    struct Region {
        protection: i32,
        max_protection: i32,
        inheritance: u32,
        offset: u64,
        statistics: [u32; 6],
        shadow_depth: u16,
        external_pager: u8,
        share_mode: u8,
        is_submap: i32,
        behavior: i32,
        object_id: u32,
        user_wired_count: u16,
        flags: u16,
        pages_reusable: u32,
        object_id_full: u64,
    }
    unsafe extern "C" {
        static mach_task_self_: u32;
        fn mach_vm_region_recurse(task: u32, address: *mut u64, size: *mut u64, depth: *mut u32, info: *mut i32, count: *mut u32) -> i32;
    }
    let span_at = |at| {
        let mut depth = 0;
        for _ in 0..16 {
            let (mut address, mut size) = (at, 0u64);
            let mut region = Region::default();
            let mut count = (std::mem::size_of::<Region>() / 4) as u32;
            // SAFETY: the out-parameters are this frame's, count words of region.
            let status = unsafe {
                mach_vm_region_recurse(mach_task_self_, &mut address, &mut size, &mut depth, (&raw mut region).cast(), &mut count)
            };
            let region_end = address.checked_add(size)?;
            if status != 0 || address > at || region_end <= at {
                return None;
            }
            if region.is_submap != 0 {
                depth += 1;
                continue;
            }
            if count != (std::mem::size_of::<Region>() / 4) as u32 || region.object_id_full == 0 {
                return None;
            }
            return Some(PageSpan {
                start: at,
                end: region_end.min(end),
                object: region.object_id_full,
                offset: region.offset.checked_add(at - address)?,
            });
        }
        None
    };
    if start >= end {
        return None;
    }
    let first = span_at(start)?;
    let mut at = first.end;
    let mut tail = Vec::new();
    while at < end {
        let span = span_at(at)?;
        at = span.end;
        tail.push(span);
    }
    Some(PageMap { first, tail })
}

#[cfg(not(target_vendor = "apple"))]
fn pages_identity(_: (u64, u64)) -> Option<PageMap> {
    None
}

/// Ranges checked and ranges found remapped since the device opened (`NoCopyPages`).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_no_copy_remaps(out: *mut u64) -> bool {
    use std::sync::atomic::Ordering::Relaxed;
    if out.is_null() {
        return false;
    }
    // SAFETY: the header's two words.
    let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
    out[0] = NO_COPY_REMAPS[0].load(Relaxed);
    out[1] = NO_COPY_REMAPS[1].load(Relaxed);
    true
}

unsafe fn no_copy(device: *mut NmbDevice, pointer: *mut c_void, length: u64, options_word: u64, deallocator: Option<Deallocator>)
                  -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        // SAFETY: the caller's contract.
        let base = NonNull::new(pointer as *mut u8).ok_or("null memory")?;
        // SAFETY: the caller's contract.
        let memory = unsafe { HostMemory::new(base) };
        let modes = options(options_word)?;
        // The runtime's live-import lookup and subsequent join are separate:
        // simultaneous first constructors can allocate distinct imports of the
        // same pages. Cover every native ABI no-copy call, including mixtures
        // of raw buffers and IOSurface textures. Each call still gets its own
        // buffer object. This ABI passes no dma-buf source; a deallocator runs
        // only when an import is freed, never under this gate. Drop it before
        // returning/formatting a failure; GPU work and resource release never
        // take it. A device's unrelated APIs and other devices remain separate.
        // The gate also holds each range's pages when a buffer was last made over it: pages other than those now (a remap) are
        // reported to the runtime first, so the buffer imports the pages at the address instead of joining a live import of the
        // earlier ones (`NoCopyPages`).
        let buffer = {
            use std::sync::atomic::Ordering::Relaxed;
            let mut gate = device.2.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
            let range = (pointer as u64, length);
            // With no live overlap the allocation cannot reuse an older import, so the
            // pre-import lookup is unnecessary. The new import still needs a baseline.
            let window = page_window(range);
            // The same index is used when the runtime borrows a larger import
            // for a contained view. Nothing holds its lock during the VM walks.
            let mut first = None;
            let mut other = Vec::new();
            device.0.visit_live_host_import_ranges(base, length, |candidate| {
                if first.is_none() {
                    first = Some(candidate);
                } else {
                    other.push(candidate);
                }
            });
            if first.is_some() {
                NO_COPY_REMAPS[0].fetch_add(1, Relaxed);
                let current = pages_identity(window);
                for candidate in first.into_iter().chain(other) {
                    let other_window = page_window(candidate);
                    let start = window.0.max(other_window.0);
                    let end = window.1.min(other_window.1);
                    let change = match (&current, gate.seen.get(&candidate)) {
                        (Some(now), Some(Some(old))) => now.first_difference(old, start, end),
                        _ => Some(start),
                    };
                    if let Some(at) = change {
                        let (page, page_end) = page_window((at, 1));
                        if let Some(address) = NonNull::new(page as *mut u8) {
                            NO_COPY_REMAPS[1].fetch_add(1, Relaxed);
                            device.0.host_range_remapped(address, page_end - page);
                        }
                        gate.seen.remove(&candidate);
                    }
                }
            }
            // SAFETY: as above.
            let buffer = unsafe { device.0.new_buffer_with_bytes_no_copy(memory, length, modes, deallocator) };
            // Pinning may replace VM objects on a write fault. Record the
            // resulting mapping even when this was the first buffer over it.
            if buffer.is_ok() {
                if gate.seen.len() >= NO_COPY_RANGES_NOTED && !gate.seen.contains_key(&range) {
                    gate.seen.clear();
                }
                gate.seen.insert(range, pages_identity(window));
            }
            buffer
        };
        Ok(boxed(NmbBuffer::of(Resource::fixed(buffer.map_err(e("no-copy buffer"))?))?))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_release(buffer: *mut NmbBuffer) {
    release(buffer)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_imported_by_pointer(buffer: *const NmbBuffer) -> bool {
    guard(false, || {
        Ok(get(buffer)?.0.live()?.host_backing() ==
            Some(metal2vulkan_runtime::HostBacking::ImportedByPointer))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_associate_surface(
    buffer: *const NmbBuffer,
    surface_id: u32,
    associate: Option<extern "C" fn(u64, u64, u32) -> bool>,
) -> bool {
    guard(false, || {
        let Some(associate) = associate.filter(|_| surface_id != 0) else {
            return Ok(false);
        };
        let buffer = &get(buffer)?.0;
        let live = buffer.live()?;
        Ok(live.associate_vk_host_surface(|memory, offset, size| {
            offset == 0 && size == buffer.bytes() && associate(memory, size, surface_id)
        }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_contents(buffer: *const NmbBuffer) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        let buffer = get(buffer)?;
        // The pointer is the buffer's for its life, as Metal's is: one handed out keeps the buffer's memory where it is.
        if buffer.1 {
            buffer.0.pin();
        }
        Ok(buffer.0.live()?.contents().map_or(std::ptr::null_mut(), |p| p.as_ptr() as *mut c_void))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_length(buffer: *const NmbBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.0.bytes()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_gpu_address(buffer: *const NmbBuffer) -> u64 {
    guard(0, || {
        let buffer = &get(buffer)?.0;
        // The address is the buffer's for its life too.
        buffer.pin();
        Ok(buffer.live()?.gpu_address().0)
    })
}

// ---- heaps ----

pub struct NmbHeap(Resource<Heap>);

/// `newHeapWithDescriptor:`: type (0 automatic, 1 placement), size, resource options. Sparse heaps are not made here.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new(device: *mut NmbDevice, heap_type: u64, size: u64, options_word: u64) -> *mut NmbHeap {
    guard(std::ptr::null_mut(), || {
        let device = get(device)?;
        let heap_type = HeapType::from_raw(heap_type).map_err(e("heap type"))?;
        if heap_type == HeapType::Sparse {
            return Err("sparse heaps are not implemented".into());
        }
        let options = options(options_word)?;
        let heap = device.0.new_heap(&HeapDescriptor::new(heap_type, size, options)).map_err(e("heap"))?;
        Ok(boxed(NmbHeap(Resource::kept(&device.3, heap, (heap_type, size, options)))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_release(heap: *mut NmbHeap) {
    release(heap)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.bytes()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_used_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.peek().map_or(0, |heap| heap.used_size())))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_allocated_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.0.peek().map_or(0, |heap| heap.current_allocated_size())))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_max_available_size(heap: *const NmbHeap, alignment: u64) -> u64 {
    guard(0, || {
        let heap = &get(heap)?.0;
        if let Some(heap) = heap.peek() {
            return heap.max_available_size(alignment).map_err(e("heap available size"));
        }
        // A discarded heap holds nothing (no resource placed in it lives): an empty heap's answer, placing nothing.
        if alignment != 0 && !alignment.is_power_of_two() {
            return Err(format!("heap available size: alignment {alignment} is not a power of two"));
        }
        Ok(match heap.recipe() {
            Some((HeapType::Automatic, ..)) => heap.bytes(),
            _ => 0,
        })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_set_purgeable_state(heap: *const NmbHeap, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(heap)?.0.set_state(state)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_hold(heap: *const NmbHeap) -> bool {
    guard(false, || Ok(get(heap)?.0.hold()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_unhold(heap: *const NmbHeap) {
    guard((), || {
        get(heap)?.0.unhold();
        Ok(())
    })
}

/// A buffer in the heap: automatic heaps place it, a placement heap takes `offset` (`u64::MAX` asks for automatic placement).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_buffer(heap: *const NmbHeap, length: u64, options_word: u64, offset: u64) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        // The tie comes first: a heap that holds a resource is not discarded.
        let (tie, heap) = (get(heap)?.0.tie(), get(heap)?.0.live()?);
        let options = options(options_word)?;
        let buffer = if offset == u64::MAX { heap.new_buffer(length, options) } else { heap.new_buffer_at_offset(length, options, offset) };
        Ok(boxed(NmbBuffer::of(Resource::tied(buffer.map_err(e("heap buffer"))?, tie))?))
    })
}

/// A texture in the heap, placed as `nmb_heap_new_buffer` places a buffer.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_texture(heap: *const NmbHeap, descriptor: *const NmbTextureDescriptor, offset: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let (tie, heap) = (get(heap)?.0.tie(), get(heap)?.0.live()?);
        let descriptor = texture_descriptor(descriptor)?;
        let texture = if offset == u64::MAX { heap.new_texture(&descriptor) } else { heap.new_texture_at_offset(&descriptor, offset) };
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(e("heap texture"))?, tie))))
    })
}

/// `heapTextureSizeAndAlignWithDescriptor:`: the bytes the texture takes of a heap and the alignment of its offset, into `out[0]` and
/// `out[1]`; false, with the reason, for a descriptor the runtime refuses.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_texture_size_and_align(device: *const NmbDevice, descriptor: *const NmbTextureDescriptor, out: *mut u64) -> bool {
    guard(false, || {
        let answer = get(device)?.0.heap_texture_size_and_align(&texture_descriptor(descriptor)?).map_err(e("heap texture size"))?;
        let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
        (out[0], out[1]) = (answer.size, answer.align);
        Ok(true)
    })
}

/// `heapBufferSizeAndAlignWithLength:options:`, as `nmb_device_heap_texture_size_and_align` answers a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_buffer_size_and_align(device: *const NmbDevice, length: u64, options_word: u64, out: *mut u64) -> bool {
    guard(false, || {
        let answer = get(device)?.0.heap_buffer_size_and_align(length, options(options_word)?);
        let out = unsafe { std::slice::from_raw_parts_mut(out, 2) };
        (out[0], out[1]) = (answer.size, answer.align);
        Ok(true)
    })
}

// ---- textures ----

#[repr(C)]
pub struct NmbTextureDescriptor {
    pub kind: u64,
    pub format: u64,
    pub width: u64,
    pub height: u64,
    pub depth: u64,
    pub levels: u64,
    pub samples: u64,
    pub array_length: u64,
    pub usage: u64,
    pub options: u64,
    pub rotation: u64,
    pub framebuffer_only: u64,
    pub is_drawable: u64,
    pub swizzle: u64,
    pub allow_gpu_optimized_contents: u64,
}

// Bit 32 distinguishes an explicit all-zero swizzle from an omitted descriptor field.
fn swizzle_of(packed: u64) -> Result<Option<TextureSwizzleChannels>, String> {
    if packed == 0 { return Ok(None); }
    let channel = |shift: u32| raw::<TextureSwizzle>((packed >> shift) & 0xff, "texture swizzle");
    Ok(Some(TextureSwizzleChannels { red: channel(0)?, green: channel(8)?, blue: channel(16)?, alpha: channel(24)? }))
}
fn swizzle_packed(s: TextureSwizzleChannels) -> u64 {
    (1u64 << 32) | s.red.as_raw() as u64 | (s.green.as_raw() as u64) << 8 | (s.blue.as_raw() as u64) << 16 | (s.alpha.as_raw() as u64) << 24
}
pub struct NmbTexture(Resource<Texture>);

fn texture_descriptor(d: *const NmbTextureDescriptor) -> Result<TextureDescriptor, String> {
    let d = get(d)?;
    let mut out = TextureDescriptor::default();
    out.texture_type = raw::<TextureType>(d.kind, "texture type")?;
    out.pixel_format = raw::<PixelFormat>(d.format, "pixel format")?;
    out.width = d.width;
    out.height = d.height;
    out.depth = d.depth;
    out.mipmap_level_count = d.levels;
    out.sample_count = d.samples;
    out.array_length = d.array_length;
    out.usage = raw::<TextureUsage>(d.usage, "texture usage")?;
    out.resource_options = options(d.options)?;
    out.rotation = d.rotation;
    out.framebuffer_only = d.framebuffer_only != 0;
    out.is_drawable = d.is_drawable != 0;
    out.allow_gpu_optimized_contents = d.allow_gpu_optimized_contents != 0;
    if let Some(swizzle) = swizzle_of(d.swizzle)? { out.swizzle = swizzle; }
    Ok(out)
}

#[cfg(test)]
mod texture_descriptor_tests {
    use super::*;

    #[test]
    fn heap_layout_preserves_the_callers_optimization_policy() {
        let mut descriptor = NmbTextureDescriptor {
            kind: TextureType::Type2D.as_raw() as u64,
            format: PixelFormat::RGBA16Float.as_raw() as u64,
            width: 242, height: 242, depth: 1, levels: 1, samples: 1, array_length: 1,
            usage: TextureUsage::SHADER_READ.as_raw() as u64,
            options: ResourceOptions::private().raw(),
            rotation: 0, framebuffer_only: 0, is_drawable: 0, swizzle: 0,
            allow_gpu_optimized_contents: 0,
        };
        assert!(!texture_descriptor(&descriptor).unwrap().allow_gpu_optimized_contents);
        descriptor.allow_gpu_optimized_contents = 1;
        assert!(texture_descriptor(&descriptor).unwrap().allow_gpu_optimized_contents);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new(device: *mut NmbDevice, descriptor: *const NmbTextureDescriptor) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let device = get(device)?;
        let texture = device.0.new_texture(&descriptor).map_err(e("texture"))?;
        // A drawable's texture is the display's: never discarded.
        Ok(boxed(NmbTexture(match descriptor.is_drawable {
            true => Resource::fixed(texture),
            false => Resource::kept(&device.3, texture, descriptor),
        })))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_buffer(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64,
                                            bytes_per_row: u64, iosurface: bool) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        // The tie comes first: a buffer with a texture over its bytes is not discarded.
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let texture = if iosurface {
            buffer.new_texture_with_iosurface_plane(&descriptor, IoSurfacePlane::new(offset, bytes_per_row, false))
        } else {
            buffer.new_texture(&descriptor, offset, bytes_per_row)
        };
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(e("texture over buffer"))?, tie))))
    })
}

/// Whether a Metal pixel format consumes both planes of a two-plane IOSurface (two-plane YCbCr
/// formats and two-plane extended-range RGB10A8 formats). Single-plane formats such as `R8Unorm`
/// (plane 0) and `RG8Unorm` (plane 1) over `'420f'` surfaces must remain plain single-plane
/// IOSurface textures so compute `ShaderWrite` paths write directly to the underlying plane pages.
fn format_uses_surface_two_planes(pf: PixelFormat) -> bool {
    metal2vulkan::metal::format::ycbcr(pf)
        || matches!(
            pf,
            PixelFormat::RGB10A82PXR10
                | PixelFormat::RGB10A82PXR10SRGB
                | PixelFormat::RGB10A82P
                | PixelFormat::RGB10A82PSRGB
                | PixelFormat::RGB10A82PPQ
                | PixelFormat::RGB10A82PHLG
        )
}

/// `newTextureWithDescriptor:iosurface:plane:` over a surface with planes: `offset` and `bytes_per_row` are the asked plane's, and a
/// two-plane surface also gives its OSType, the asked plane, its size, plane 1's offset and rows (`chroma`, 0 and 0 for one plane),
/// and optional `kIOSurfaceYCbCrMatrix` attachment string, which a two-plane texture reads its second plane and color matrix from.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_surface(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64,
                                             bytes_per_row: u64, pixel_format: u32, plane: u64, width: u64, height: u64,
                                             chroma_offset: u64, chroma_bytes_per_row: u64,
                                             ycbcr_matrix: *const c_char) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let mut surface = IoSurfacePlane::new(offset, bytes_per_row, true);
        if chroma_bytes_per_row != 0 && format_uses_surface_two_planes(descriptor.pixel_format) {
            let mut facts = IoSurfaceYCbCr::new(pixel_format, plane, [width, height], chroma_offset, chroma_bytes_per_row);
            if !ycbcr_matrix.is_null() {
                // SAFETY: caller passes a valid NUL-terminated UTF-8/ASCII C string from kIOSurfaceYCbCrMatrix.
                if let Ok(matrix_str) = unsafe { CStr::from_ptr(ycbcr_matrix) }.to_str() {
                    if !matrix_str.is_empty() {
                        facts = facts.with_matrix(SurfaceYCbCrMatrix::from_attachment(matrix_str));
                    }
                }
            }
            // A two-plane YCbCr texture that is only sampled is made over the surface's planes alone where the runtime can
            // (bridge patch 0035): no converted image of the picture's size is made or kept for it. Any call but a slot binding
            // makes the texture with its image, as it was always made, and uses that from then on.
            let read_only_ycbcr = metal2vulkan::metal::format::ycbcr(descriptor.pixel_format)
                && descriptor.usage == TextureUsage::SHADER_READ;
            if read_only_ycbcr && ycbcr_planes_on() {
                let light = buffer.new_texture_with_iosurface_plane(&descriptor, surface.with_ycbcr(facts.with_planes_alone()));
                let light = light.map_err(e("texture over surface"))?;
                if !light.is_planes_alone() {
                    return Ok(boxed(NmbTexture(Resource::tied(light, tie))));
                }
                let (buffer, whole) = (Buffer::clone(&buffer), surface.with_ycbcr(facts));
                let make = move || buffer.new_texture_with_iosurface_plane(&descriptor, whole).map_err(e("texture over surface"));
                return Ok(boxed(NmbTexture(Resource::forms(light, tie, make))));
            }
            surface = surface.with_ycbcr(facts);
        }
        let texture = buffer.new_texture_with_iosurface_plane(&descriptor, surface);
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(e("texture over surface"))?, tie))))
    })
}

/// False where `NATIVE_METAL_YCBCR_PLANES=0` (the boot argument `gpu-ycbcr-planes=0`): every two-plane YCbCr surface texture is then
/// made with its converted image, as before bridge patch 0035, for a comparison on the same image. Read once.
fn ycbcr_planes_on() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("NATIVE_METAL_YCBCR_PLANES").is_none_or(|value| value != "0"))
}

/// The process's two-plane YCbCr surface textures, into the caller's fourteen words: made over their planes alone, made with their
/// converted image, images made later for a texture over its planes at a slot binding that needed one, textures over their planes
/// that another call made whole, the converted images alive now and the bytes they and their staging copies hold; then the
/// textures whose planes a function reads in place, and those that keep their image alone by the reason: the device, the layout
/// (another format, plane 1), a swizzle, the planes' offset, their element count, planes past the surface, no texel buffer view.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_ycbcr_surface_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null counts".into());
        }
        // SAFETY: the header's fourteen words.
        let out = unsafe { std::slice::from_raw_parts_mut(out, 14) };
        let (c, w) = (metal2vulkan_runtime::ycbcr_surface_counts(), get(device)?.0.work_counts());
        out.copy_from_slice(&[c.planes_alone, c.with_image, c.images_later, crate::purge::made_whole(), c.images_alive, c.image_bytes_alive,
                              w.ycbcr_textures_in_place, w.ycbcr_images_kept_device, w.ycbcr_images_kept_layout,
                              w.ycbcr_images_kept_swizzle, w.ycbcr_images_kept_alignment, w.ycbcr_images_kept_elements,
                              w.ycbcr_images_kept_reach, w.ycbcr_images_kept_view]);
        Ok(true)
    })
}

/// `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` (Apple SPI).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_linear(buffer: *mut NmbBuffer, descriptor: *const NmbTextureDescriptor, offset: u64, bytes_per_row: u64,
                                         bytes_per_image: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let descriptor = texture_descriptor(descriptor)?;
        let (tie, buffer) = (get(buffer)?.0.tie(), get(buffer)?.0.live()?);
        let texture = buffer.new_linear_texture(&descriptor, offset, bytes_per_row, bytes_per_image);
        Ok(boxed(NmbTexture(Resource::tied(texture.map_err(e("linear texture"))?, tie))))
    })
}

/// A view of `texture`: of the whole texture as `format` where `whole`, else of `levels` and `slices` (start, count) as `format` and `kind`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view(texture: *mut NmbTexture, format: u64, kind: u64, levels: *const u64, slices: *const u64, whole: bool)
                                       -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        // The tie comes first: a texture with a view of it is not discarded, since the view shares its memory.
        let (tie, t) = (get(texture)?.0.tie(), get(texture)?.0.live()?);
        let format = raw::<PixelFormat>(format, "pixel format")?;
        let view = if whole {
            t.new_texture_view(format)
        } else {
            if levels.is_null() || slices.is_null() {
                return Err("null levels or slices".into());
            }
            // SAFETY: the header's two words each.
            let (l, s) = unsafe { (std::slice::from_raw_parts(levels, 2), std::slice::from_raw_parts(slices, 2)) };
            let ranges = (l[0]..l[0].checked_add(l[1]).ok_or("levels overflow")?, s[0]..s[0].checked_add(s[1]).ok_or("slices overflow")?);
            t.new_texture_view_with_levels_slices(format, raw::<TextureType>(kind, "texture type")?, ranges.0, ranges.1)
        };
        Ok(boxed(NmbTexture(Resource::tied(view.map_err(e("texture view"))?, tie))))
    })
}

/// `setPurgeableState:` on a texture: the answer as Metal's raw state, 0 where it fails. Bit 8 is set where the texture's contents
/// were discarded and placing it again failed: the answer's low byte is still Empty, and the reason is the last error.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_set_purgeable_state(texture: *const NmbTexture, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(texture)?.0.set_state(state)
    })
}

/// `setPurgeableState:` on a buffer, as on a texture.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_set_purgeable_state(buffer: *const NmbBuffer, state: u64) -> u64 {
    guard(0, || {
        let state = PurgeableState::from_raw(state).map_err(e("purgeable state"))?;
        get(buffer)?.0.set_state(state)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_release(texture: *mut NmbTexture) {
    release(texture)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_describe(texture: *const NmbTexture, out: *mut NmbTextureDescriptor) {
    guard((), || {
        let t = get(texture)?.0.slot()?;
        let out = get_mut(out)?;
        *out = NmbTextureDescriptor {
            kind: t.texture_type().as_raw() as u64,
            format: t.pixel_format().as_raw() as u64,
            width: t.width(),
            height: t.height(),
            depth: t.depth(),
            levels: t.mipmap_level_count(),
            samples: t.sample_count(),
            array_length: t.array_length(),
            usage: t.usage().as_raw() as u64,
            options: t.resource_options().raw(),
            rotation: t.rotation(),
            framebuffer_only: u64::from(t.framebuffer_only()),
            is_drawable: u64::from(t.is_drawable()),
            swizzle: swizzle_packed(t.swizzle()),
            allow_gpu_optimized_contents: u64::from(t.allow_gpu_optimized_contents()),
        };
        Ok(())
    })
}

fn region(r: *const u64) -> Result<Region, String> {
    if r.is_null() {
        return Err("null region".into());
    }
    // SAFETY: the header's six words.
    let r = unsafe { std::slice::from_raw_parts(r, 6) };
    Ok(Region::new_3d(r[0], r[1], r[2], r[3], r[4], r[5]))
}

fn triple(v: *const u64) -> Result<[u64; 3], String> {
    if v.is_null() {
        return Err("null origin or size".into());
    }
    // SAFETY: the header's three words.
    let v = unsafe { std::slice::from_raw_parts(v, 3) };
    Ok([v[0], v[1], v[2]])
}

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_replace(texture: *mut NmbTexture, region_words: *const u64, level: u64, slice: u64,
                                             bytes: *const c_void, bytes_per_row: u64, bytes_per_image: u64, length: u64) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length as usize) };
        get(texture)?.0.live()?.replace_region(region(region_words)?, level, slice, bytes, bytes_per_row, bytes_per_image)
            .map_err(e("replace region"))?;
        Ok(true)
    })
}

/// # Safety
/// `bytes` holds `length` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_get_bytes(texture: *const NmbTexture, bytes: *mut c_void, bytes_per_row: u64, bytes_per_image: u64,
                                               length: u64, region_words: *const u64, level: u64, slice: u64) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts_mut(bytes as *mut u8, length as usize) };
        get(texture)?.0.live()?.get_bytes(bytes, bytes_per_row, bytes_per_image, region(region_words)?, level, slice)
            .map_err(e("get bytes"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_enable_external_standing(texture: *const NmbTexture) {
    let _ = guard((), || {
        get(texture)?.0.live()?.enable_external_standing();
        Ok(())
    });
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_invalidate_standing(texture: *const NmbTexture) {
    let _ = guard((), || {
        get(texture)?.0.live()?.invalidate_standing();
        Ok(())
    });
}

// ---- libraries and functions ----

pub struct NmbLibrary(Library, Vec<String>);
pub struct NmbDynamicLibrary(DynamicLibrary);
pub struct NmbFunction(Function);
pub struct NmbFunctionHandle(FunctionHandle);
pub struct NmbVisibleFunctionTable(VisibleFunctionTable);
pub struct NmbRateMap(RasterizationRateMap);

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_library_new(device: *mut NmbDevice, bytes: *const c_void, length: usize, air: bool) -> *mut NmbLibrary {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        if bytes.is_null() || length == 0 {
            return Err("no library bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length) };
        let library = if air {
            device.new_library_with_compile_library(metal2vulkan::library::Library::from_air(bytes).map_err(e("AIR"))?)
        } else {
            device.new_library_with_data(crate::air_slice(bytes).ok_or("metallib without an AIR64 slice")?).map_err(e("metallib"))?
        };
        let names = library.function_names();
        Ok(boxed(NmbLibrary(library, names)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_release(library: *mut NmbLibrary) {
    release(library)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_type(library: *const NmbLibrary) -> u64 {
    guard(0, || {
        Ok(match get(library)?.0.library_type() {
            LibraryType::Dynamic => 1,
            _ => 0,
        })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_install_name(library: *const NmbLibrary, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(get(library)?.0.install_name().map_or(0, |s| copy_out(s, out, size))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_new(device: *mut NmbDevice, library: *mut NmbLibrary) -> *mut NmbDynamicLibrary {
    guard(std::ptr::null_mut(), || {
        let dynlib = get(device)?.0.new_dynamic_library(&get(library)?.0).map_err(e("dynamic library"))?;
        Ok(boxed(NmbDynamicLibrary(dynlib)))
    })
}

/// # Safety
/// `path` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_dynamic_library_new_with_url(device: *mut NmbDevice, path: *const c_char) -> *mut NmbDynamicLibrary {
    guard(std::ptr::null_mut(), || {
        if path.is_null() {
            return Err("null dynamic library path".into());
        }
        // SAFETY: the caller's contract.
        let path = PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned());
        let dynlib = get(device)?.0.new_dynamic_library_with_url(&path).map_err(e("dynamic library"))?;
        Ok(boxed(NmbDynamicLibrary(dynlib)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_release(library: *mut NmbDynamicLibrary) {
    release(library)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_dynamic_library_install_name(library: *const NmbDynamicLibrary, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(get(library)?.0.install_name(), out, size)))
}

/// # Safety
/// `path` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_dynamic_library_serialize(library: *const NmbDynamicLibrary, path: *const c_char) -> bool {
    guard(false, || {
        if path.is_null() {
            return Err("null path".into());
        }
        // SAFETY: the caller's contract.
        let path = PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned());
        get(library)?.0.serialize_to_url(&path).map_err(e("dynamic library serialize"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_function_count(library: *const NmbLibrary) -> u32 {
    guard(0, || Ok(get(library)?.1.len() as u32))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_library_function_name(library: *const NmbLibrary, index: u32, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let names = &get(library)?.1;
        Ok(copy_out(names.get(index as usize).ok_or("function index")?, out, size))
    })
}

/// # Safety
/// `name` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new(library: *mut NmbLibrary, name: *const c_char) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        Ok(boxed(NmbFunction(get(library)?.0.new_function_with_name(name).map_err(e("function"))?)))
    })
}

#[repr(C)]
pub struct NmbConstant {
    pub kind: u64,
    pub index: u64,
    pub name: *const c_char,
    pub bytes: *const c_void,
    pub length: u64,
}

/// # Safety
/// `name` is a C string; `constants` holds `count` entries whose names are C strings (or null) and whose bytes hold `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_specialized(library: *mut NmbLibrary, name: *const c_char, constants: *const NmbConstant,
                                                      count: u32) -> *mut NmbFunction {
    // SAFETY: the caller's contract.
    unsafe { specialized(library, name, constants, count, false) }
}

/// The same with every declared constant the caller did not give a value set to zero (false for a bool). Metal accepts a function
/// whose code reads a constant nobody set; the translator needs a value (`NeedsInput(FunctionConstant)`), and zero is what such a
/// read yields there. The frontend retries a pipeline with this variant only after the specialized one was refused for that reason.
///
/// # Safety
/// As for `nmb_function_new_specialized`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_specialized_zero_rest(library: *mut NmbLibrary, name: *const c_char,
                                                                constants: *const NmbConstant, count: u32) -> *mut NmbFunction {
    // SAFETY: the caller's contract.
    unsafe { specialized(library, name, constants, count, true) }
}

unsafe fn parse_constants(constants: *const NmbConstant, count: u32) -> Result<FunctionConstantValues, String> {
    if constants.is_null() && count > 0 {
        return Err("null constants".into());
    }
    // SAFETY: the caller's contract.
    let constants = if count == 0 { &[][..] } else { unsafe { std::slice::from_raw_parts(constants, count as usize) } };
    let mut values = FunctionConstantValues::defaults();
    for c in constants {
        if c.bytes.is_null() {
            return Err("constant without bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(c.bytes as *const u8, c.length as usize) };
        let value = FunctionConstantValue::new(raw::<DataType>(c.kind, "constant type")?, bytes.to_vec());
        if c.name.is_null() {
            values.by_index.insert(u32::try_from(c.index).map_err(e("constant index"))?, value);
        } else {
            // SAFETY: the caller's contract.
            let key = unsafe { CStr::from_ptr(c.name) }.to_str().map_err(e("constant name"))?;
            values.by_name.insert(key.to_string(), value);
        }
    }
    Ok(values)
}

unsafe fn specialized(library: *mut NmbLibrary, name: *const c_char, constants: *const NmbConstant, count: u32,
                      zero_rest: bool) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        let mut values = unsafe { parse_constants(constants, count)? };
        if zero_rest {
            let generic = get(library)?.0.new_function_with_name(name).map_err(e("function"))?;
            for (key, constant) in generic.function_constants_dictionary().map_err(e("function constants"))? {
                if values.by_name.contains_key(&key) || values.by_index.contains_key(&constant.index()) {
                    continue;
                }
                let ty = constant.data_type();
                let bytes = constant_bytes(ty.as_raw());
                if bytes == 0 {
                    return Err(format!("function constant {key} of type {}", ty.as_raw()));
                }
                values.by_index.insert(constant.index(), FunctionConstantValue::new(ty, vec![0; bytes]));
            }
        }
        let function = get(library)?.0.new_function_with_name_constant_values(name, &values).map_err(e("specialized function"))?;
        Ok(boxed(NmbFunction(function)))
    })
}

/// `newFunctionWithDescriptor:error:` — preserves `MTLFunctionOptions` (including `COMPILE_TO_BINARY`) and `specializedName`.
///
/// # Safety
/// `name` is a C string; `specialized_name` is null or a C string; `constants` holds `count` valid records if `has_constants`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_with_descriptor(
    library: *mut NmbLibrary,
    name: *const c_char,
    specialized_name: *const c_char,
    constants: *const NmbConstant,
    count: u32,
    has_constants: bool,
    options: u64,
) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        let mut desc = FunctionDescriptor::new(name);
        if !specialized_name.is_null() {
            // SAFETY: the caller's contract.
            let alias = unsafe { CStr::from_ptr(specialized_name) }.to_str().map_err(e("specialized name"))?;
            desc.specialized_name = Some(alias.to_string());
        }
        if has_constants {
            desc.constant_values = Some(unsafe { parse_constants(constants, count)? });
        }
        desc.options = raw::<FunctionOptions>(options, "function options")?;
        let function = get(library)?.0.new_function_with_descriptor(&desc).map_err(e("function descriptor"))?;
        Ok(boxed(NmbFunction(function)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_options(function: *const NmbFunction) -> u64 {
    guard(0, || Ok(get(function)?.0.options().as_raw() as u64))
}

/// Packed bytes of a function constant's `MTLDataType` (scalars and vectors), 0 for a type that is not given a value.
fn constant_bytes(raw: u32) -> usize {
    // MTLDataType numbers each scalar family's 1-, 2-, 3- and 4-lane types consecutively; a value is packed, lanes times the scalar.
    let (first, scalar) = match raw {
        3..=6 => (3, 4),       // float
        16..=19 => (16, 2),    // half
        29..=32 => (29, 4),    // int
        33..=36 => (33, 4),    // uint
        37..=40 => (37, 2),    // short
        41..=44 => (41, 2),    // ushort
        45..=48 => (45, 1),    // char
        49..=52 => (49, 1),    // uchar
        53..=56 => (53, 1),    // bool
        81..=84 => (81, 8),    // long
        85..=88 => (85, 8),    // ulong
        121..=124 => (121, 2), // bfloat
        _ => return 0,
    };
    (raw - first + 1) as usize * scalar
}

/// The library's function `name` with every function constant it declares set to zero (false for a bool), for shader priming: a
/// function whose code uses a constant's value is otherwise refused (`NeedsInput(FunctionConstant)`), and this variant still takes its
/// module through decoding, translation and the driver. Null when a constant's type takes no value.
///
/// # Safety
/// `name` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_new_zero_constants(library: *mut NmbLibrary, name: *const c_char) -> *mut NmbFunction {
    guard(std::ptr::null_mut(), || {
        if name.is_null() {
            return Err("null function name".into());
        }
        // SAFETY: the caller's contract.
        let name = unsafe { CStr::from_ptr(name) }.to_str().map_err(e("function name"))?;
        let library = &get(library)?.0;
        let generic = library.new_function_with_name(name).map_err(e("function"))?;
        let mut values = FunctionConstantValues::defaults();
        for (key, constant) in generic.function_constants_dictionary().map_err(e("function constants"))? {
            let ty = constant.data_type();
            let bytes = constant_bytes(ty.as_raw());
            if bytes == 0 {
                return Err(format!("function constant {key} of type {}", ty.as_raw()));
            }
            values.by_index.insert(constant.index(), FunctionConstantValue::new(ty, vec![0; bytes]));
        }
        let function = library.new_function_with_name_constant_values(name, &values).map_err(e("zero-specialized function"))?;
        Ok(boxed(NmbFunction(function)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_release(function: *mut NmbFunction) {
    release(function)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_type(function: *const NmbFunction) -> u64 {
    guard(0, || Ok(get(function)?.0.function_type().map_err(e("function type"))?.as_raw() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_attribute_count(function: *const NmbFunction) -> i32 {
    guard(-1, || Ok(get(function)?.0.stage_input_attributes().map_err(e("function attributes"))?.map_or(0, |a| a.len() as i32)))
}

/// # Safety
/// `name` has `capacity` writable bytes and `facts` holds five writable words.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_attribute_at(function: *const NmbFunction, at: u32, name: *mut c_char,
                                                capacity: usize, facts: *mut u64) -> usize {
    guard(0, || {
        let attributes = get(function)?.0.stage_input_attributes().map_err(e("function attributes"))?.unwrap_or_default();
        let a = attributes.get(at as usize).ok_or("function attribute index")?;
        if facts.is_null() { return Err("null attribute facts".into()); }
        let values = [a.attribute_index() as u64, a.attribute_type().as_raw() as u64, a.is_active() as u64,
                      a.is_patch_data() as u64, a.is_patch_control_point_data() as u64];
        // SAFETY: the caller supplies five writable words.
        unsafe { std::ptr::copy_nonoverlapping(values.as_ptr(), facts, values.len()); }
        Ok(copy_out(a.name(), name, capacity))
    })
}

/// `patchType`: 0 (none) for a function other than a post-tessellation vertex function.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_patch_type(function: *const NmbFunction) -> u64 {
    guard(0, || Ok(get(function)?.0.patch_type().map_err(e("patch type"))?.as_raw() as u64))
}

/// `patchControlPointCount`: -1 for no patch, or a patch that states no count.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_patch_control_point_count(function: *const NmbFunction) -> i64 {
    guard(-1, || Ok(get(function)?.0.patch_control_point_count().map_err(e("patch control point count"))?.map_or(-1, i64::from)))
}

// ---- pipelines and states ----

pub struct NmbComputePipeline(ComputePipelineState);
pub struct NmbRenderPipeline(RenderPipelineState);
pub struct NmbSampler(SamplerState);
pub struct NmbDepthStencil(DepthStencilState);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_new(device: *mut NmbDevice, function: *mut NmbFunction) -> *mut NmbComputePipeline {
    // SAFETY: null options names no array, the existing handles follow this ABI.
    unsafe { nmb_compute_pipeline_new_with_options(device, function, std::ptr::null()) }
}

/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_compute_pipeline_new_with_options(device: *mut NmbDevice, function: *mut NmbFunction,
                                                              options: *const NmbPipelineOptions) -> *mut NmbComputePipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_compute_pipeline_state_with_function(&get(function)?.0, &resolved);
        Ok(boxed(NmbComputePipeline(state.map_err(e("compute pipeline"))?)))
    })
}

#[repr(C)]
pub struct NmbComputePipelineDescriptor {
    pub function: *mut NmbFunction,
    pub max_threads: u64,
    pub multiple_of_execution_width: u64,
    pub indirect: u64,
    pub max_call_stack_depth: u64,
    pub adding_binary_functions: u64,
    pub mutability: [u64; 31],
    pub linked: *const *mut NmbFunction,
    pub linked_count: u64,
    pub private_linked: *const *mut NmbFunction,
    pub private_linked_count: u64,
    pub binary_linked: *const *mut NmbFunction,
    pub binary_linked_count: u64,
    pub preloaded: *const *mut NmbDynamicLibrary,
    pub preloaded_count: u64,
}

/// The linked functions of a counted array of live function handles.
fn linked_list(functions: *const *mut NmbFunction, count: u64) -> Result<Vec<LinkedFunction>, String> {
    if count == 0 {
        return Ok(Vec::new());
    }
    if functions.is_null() {
        return Err("null linked functions".into());
    }
    // SAFETY: the caller's contract: `count` live handles.
    let handles = unsafe { std::slice::from_raw_parts(functions, usize::try_from(count).map_err(e("linked function count"))?) };
    handles.iter().map(|&function| Ok(get(function)?.0.linked_function())).collect()
}

/// The preloaded dynamic libraries of a counted array of live dynamic library handles.
fn preloaded_list(libraries: *const *mut NmbDynamicLibrary, count: u64) -> Result<DynamicLibraries, String> {
    let mut out = DynamicLibraries::new();
    if count == 0 {
        return Ok(out);
    }
    if libraries.is_null() {
        return Err("null preloaded libraries".into());
    }
    // SAFETY: the caller's contract: `count` live handles.
    let handles = unsafe { std::slice::from_raw_parts(libraries, usize::try_from(count).map_err(e("preloaded library count"))?) };
    for &lib in handles {
        out.preloaded.push(get(lib)?.0.preloaded_library());
    }
    Ok(out)
}

fn compute_descriptor(descriptor: *const NmbComputePipelineDescriptor) -> Result<ComputePipelineDescriptor, String> {
    let d = get(descriptor)?;
    let mut linked = LinkedFunctions::new();
    linked.functions = linked_list(d.linked, d.linked_count)?;
    linked.private_functions = linked_list(d.private_linked, d.private_linked_count)?;
    linked.binary_functions = linked_list(d.binary_linked, d.binary_linked_count)?;
    let libraries = preloaded_list(d.preloaded, d.preloaded_count)?;
    let kernel = get(d.function)?.0.function_descriptor().with_linked(linked).with_libraries(libraries);
    let mut out = ComputePipelineDescriptor::new(StageSource::Function(kernel));
    out.max_total_threads_per_threadgroup = if d.max_threads == 0 { None } else { Some(u32::try_from(d.max_threads).map_err(e("compute max threads"))?) };
    out.threadgroup_size_is_multiple_of_execution_width = d.multiple_of_execution_width != 0;
    out.support_indirect_command_buffers = d.indirect != 0;
    out.max_call_stack_depth = u32::try_from(d.max_call_stack_depth).map_err(e("compute stack depth"))?;
    out.support_adding_binary_functions = d.adding_binary_functions != 0;
    for (index, &mutability) in d.mutability.iter().enumerate() {
        if mutability != 0 {
            out.buffers.insert(index as u32, raw::<metal2vulkan::metal::Mutability>(mutability, "buffer mutability")?);
        }
    }
    Ok(out)
}

/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_compute_pipeline_new_with_descriptor(device: *mut NmbDevice, descriptor: *const NmbComputePipelineDescriptor,
                                                                 options: *const NmbPipelineOptions) -> *mut NmbComputePipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_compute_pipeline_state(&compute_descriptor(descriptor)?, &resolved).map_err(e("compute pipeline"))?;
        Ok(boxed(NmbComputePipeline(state)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_release(pipeline: *mut NmbComputePipeline) {
    release(pipeline)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_max_threads(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.max_total_threads_per_threadgroup() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_execution_width(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.thread_execution_width() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_static_threadgroup_memory(pipeline: *const NmbComputePipeline) -> u64 {
    guard(0, || Ok(get(pipeline)?.0.static_threadgroup_memory_length() as u64))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_imageblock_memory_length(pipeline: *const NmbComputePipeline, dimensions: *const u64) -> u64 {
    guard(0, || {
        let d = triple(dimensions)?;
        Ok(get(pipeline)?.0.imageblock_memory_length_for_dimensions(Size::new(d[0], d[1], d[2])))
    })
}

#[repr(C)]
pub struct NmbColorAttachment {
    pub format: u64,
    pub write_mask: u64,
    pub blending: u64,
    pub source_rgb: u64,
    pub destination_rgb: u64,
    pub rgb_operation: u64,
    pub source_alpha: u64,
    pub destination_alpha: u64,
    pub alpha_operation: u64,
}

#[repr(C)]
pub struct NmbVertexAttribute {
    pub format: u64,
    pub offset: u64,
    pub buffer: u64,
}

#[repr(C)]
pub struct NmbVertexLayout {
    pub stride: u64,
    pub step_function: u64,
    pub step_rate: u64,
}

#[repr(C)]
pub struct NmbRenderPipelineDescriptor {
    pub vertex: *mut NmbFunction,
    pub fragment: *mut NmbFunction,
    pub colors: [NmbColorAttachment; 8],
    pub depth_format: u64,
    pub stencil_format: u64,
    pub samples: u64,
    pub topology: u64,
    pub rasterization: u64,
    pub vertex_inputs: u64,
    pub attributes: [NmbVertexAttribute; 31],
    pub layouts: [NmbVertexLayout; 31],
    pub tessellation: NmbTessellation,
    pub vertex_linked: *const *mut NmbFunction,
    pub vertex_linked_count: u64,
    pub vertex_private_linked: *const *mut NmbFunction,
    pub vertex_private_linked_count: u64,
    pub fragment_linked: *const *mut NmbFunction,
    pub fragment_linked_count: u64,
    pub fragment_private_linked: *const *mut NmbFunction,
    pub fragment_private_linked_count: u64,
    /// supportIndirectCommandBuffers (appended field; zeroed descriptors: no).
    pub indirect: u64,
    /// The descriptor's private OpenGL-on-Metal state (appended; zeroed descriptors: Metal's defaults).
    pub private_state: NmbPrivateRenderState,
    pub vertex_binary_linked: *const *mut NmbFunction,
    pub vertex_binary_linked_count: u64,
    pub fragment_binary_linked: *const *mut NmbFunction,
    pub fragment_binary_linked_count: u64,
    pub vertex_preloaded: *const *mut NmbDynamicLibrary,
    pub vertex_preloaded_count: u64,
    pub fragment_preloaded: *const *mut NmbDynamicLibrary,
    pub fragment_preloaded_count: u64,
    pub support_adding_vertex_binary_functions: u64,
    pub support_adding_fragment_binary_functions: u64,
    pub max_vertex_call_stack_depth: u64,
    pub max_fragment_call_stack_depth: u64,
}

/// `PrivateRenderState` as plain words; `present` 0 leaves every default.
#[repr(C)]
pub struct NmbPrivateRenderState {
    pub present: u64,
    pub sample_mask: u64,
    pub sample_coverage_bits: u64,
    pub sample_coverage_invert: u64,
    pub alpha_test_enabled: u64,
    pub alpha_test_function: u64,
    pub logic_operation_enabled: u64,
    pub logic_operation: u64,
    pub clip_distance_enable_mask: u64,
    pub fragment_depth_compare_clamp_mask: u64,
    pub open_gl_mode_enabled: u64,
}

/// A post-tessellation vertex function's state; `tessellates` 0 leaves the descriptor's tessellation unset.
#[repr(C)]
pub struct NmbTessellation {
    pub tessellates: u64,
    pub max_factor: u64,
    pub partition_mode: u64,
    pub factor_format: u64,
    pub factor_step_function: u64,
    pub output_winding: u64,
    pub control_point_index_type: u64,
    pub factor_scale_enabled: u64,
}

fn optional_format(value: u64) -> Result<Option<PixelFormat>, String> {
    if value == 0 { Ok(None) } else { raw::<PixelFormat>(value, "pixel format").map(Some) }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_new(device: *mut NmbDevice, descriptor: *const NmbRenderPipelineDescriptor) -> *mut NmbRenderPipeline {
    // SAFETY: null options names no array; the device/descriptor handles follow the existing ABI.
    unsafe { nmb_render_pipeline_new_with_options(device, descriptor, std::ptr::null()) }
}

#[repr(C)]
pub struct NmbPipelineOptions {
    pub flags: u64,
    pub archives: *const *mut NmbBinaryArchive,
    pub archive_count: usize,
}

/// # Safety
/// The options record and its counted archive array are valid for this call.
unsafe fn pipeline_options(options: *const NmbPipelineOptions) -> Result<PipelineOptions, String> {
    let mut resolved = PipelineOptions::default();
    if let Some(options) = unsafe { options.as_ref() } {
        resolved.options = PipelineOption::from_raw(options.flags);
        if options.archive_count > 0 {
            if options.archives.is_null() || options.archive_count > isize::MAX as usize / std::mem::size_of::<*mut NmbBinaryArchive>() {
                return Err("invalid binary archive array".into());
            }
            let archives = unsafe { std::slice::from_raw_parts(options.archives, options.archive_count) };
            for &archive in archives {
                resolved.binary_archives.push(get(archive)?.0.clone());
            }
        }
    }
    Ok(resolved)
}

/// # Safety
/// `options` is null or a valid record; its array holds `archive_count` live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_render_pipeline_new_with_options(device: *mut NmbDevice, descriptor: *const NmbRenderPipelineDescriptor,
                                                              options: *const NmbPipelineOptions) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        let resolved = unsafe { pipeline_options(options)? };
        let state = device.new_render_pipeline_state(&render_descriptor(descriptor)?, &resolved).map_err(e("render pipeline"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

fn render_descriptor(descriptor: *const NmbRenderPipelineDescriptor) -> Result<RenderPipelineDescriptor, String> {
        let d = get(descriptor)?;
        // Each stage's linked functions and preloaded dynamic libraries ride on its function descriptor.
        let stage_linked = |functions, count, private, private_count, binary, binary_count| -> Result<LinkedFunctions, String> {
            let mut linked = LinkedFunctions::new();
            linked.functions = linked_list(functions, count)?;
            linked.private_functions = linked_list(private, private_count)?;
            linked.binary_functions = linked_list(binary, binary_count)?;
            Ok(linked)
        };
        let vertex = get(d.vertex)?.0.function_descriptor()
            .with_linked(stage_linked(d.vertex_linked, d.vertex_linked_count, d.vertex_private_linked, d.vertex_private_linked_count,
                                      d.vertex_binary_linked, d.vertex_binary_linked_count)?)
            .with_libraries(preloaded_list(d.vertex_preloaded, d.vertex_preloaded_count)?);
        let mut out = RenderPipelineDescriptor::new(StageSource::Function(vertex));
        out.support_indirect_command_buffers = d.indirect != 0;
        out.support_adding_vertex_binary_functions = d.support_adding_vertex_binary_functions != 0;
        out.support_adding_fragment_binary_functions = d.support_adding_fragment_binary_functions != 0;
        if d.max_vertex_call_stack_depth != 0 {
            out.max_vertex_call_stack_depth = u32::try_from(d.max_vertex_call_stack_depth).map_err(e("vertex stack depth"))?;
        }
        if d.max_fragment_call_stack_depth != 0 {
            out.max_fragment_call_stack_depth = u32::try_from(d.max_fragment_call_stack_depth).map_err(e("fragment stack depth"))?;
        }
        if !d.fragment.is_null() {
            let fragment = get(d.fragment)?.0.function_descriptor()
                .with_linked(stage_linked(d.fragment_linked, d.fragment_linked_count, d.fragment_private_linked, d.fragment_private_linked_count,
                                          d.fragment_binary_linked, d.fragment_binary_linked_count)?)
                .with_libraries(preloaded_list(d.fragment_preloaded, d.fragment_preloaded_count)?);
            out.fragment = Some(StageSource::Function(fragment));
        }
        for (slot, c) in out.color_attachments.iter_mut().zip(d.colors.iter()) {
            if c.format == 0 {
                continue;
            }
            let mut a = ColorAttachmentDescriptor::new(raw::<PixelFormat>(c.format, "color format")?);
            a.write_mask = raw::<ColorWriteMask>(c.write_mask, "write mask")?;
            a.blending_enabled = c.blending != 0;
            a.source_rgb_blend_factor = raw::<BlendFactor>(c.source_rgb, "blend factor")?;
            a.destination_rgb_blend_factor = raw::<BlendFactor>(c.destination_rgb, "blend factor")?;
            a.rgb_blend_operation = raw::<BlendOperation>(c.rgb_operation, "blend operation")?;
            a.source_alpha_blend_factor = raw::<BlendFactor>(c.source_alpha, "blend factor")?;
            a.destination_alpha_blend_factor = raw::<BlendFactor>(c.destination_alpha, "blend factor")?;
            a.alpha_blend_operation = raw::<BlendOperation>(c.alpha_operation, "blend operation")?;
            *slot = Some(a);
        }
        out.depth_format = optional_format(d.depth_format)?;
        out.stencil_format = optional_format(d.stencil_format)?;
        out.raster_sample_count = d.samples.max(1) as u32;
        out.input_primitive_topology = raw::<PrimitiveTopologyClass>(d.topology, "topology")?;
        out.rasterization_enabled = d.rasterization != 0;
        if d.vertex_inputs != 0 {
            let mut inputs = VertexDescriptor::new();
            for (i, a) in d.attributes.iter().enumerate() {
                if a.format == 0 {
                    continue;
                }
                inputs.attributes.insert(i as u32, VertexAttributeDescriptor::new(raw::<VertexFormat>(a.format, "vertex format")?,
                                                                                    a.offset as u32, a.buffer as u32));
                if let Some(l) = d.layouts.get(a.buffer as usize) {
                    let mut layout = VertexBufferLayoutDescriptor::new(Some(l.stride as u32));
                    layout.step_function = raw::<VertexStepFunction>(l.step_function, "step function")?;
                    layout.step_rate = l.step_rate as u32;
                    inputs.layouts.insert(a.buffer as u32, layout);
                }
            }
            out.vertex_descriptor = Some(inputs);
        }
        let t = &d.tessellation;
        if t.tessellates != 0 {
            let mut tessellation = TessellationDescriptor::default();
            tessellation.max_tessellation_factor = u32::try_from(t.max_factor).map_err(|_| "tessellation factor".to_string())?;
            tessellation.partition_mode = raw::<TessellationPartitionMode>(t.partition_mode, "partition mode")?;
            tessellation.factor_format = raw::<TessellationFactorFormat>(t.factor_format, "factor format")?;
            tessellation.factor_step_function = raw::<TessellationFactorStepFunction>(t.factor_step_function, "factor step function")?;
            tessellation.output_winding_order = raw::<Winding>(t.output_winding, "output winding")?;
            tessellation.control_point_index_type = raw::<TessellationControlPointIndexType>(t.control_point_index_type,
                                                                                             "control point index type")?;
            tessellation.factor_scale_enabled = t.factor_scale_enabled != 0;
            out.tessellation = Some(tessellation);
        }
        let s = &d.private_state;
        if s.present != 0 {
            let p = &mut out.private;
            p.sample_mask = s.sample_mask;
            p.sample_coverage = f32::from_bits(s.sample_coverage_bits as u32);
            p.sample_coverage_invert = s.sample_coverage_invert != 0;
            p.alpha_test_enabled = s.alpha_test_enabled != 0;
            p.alpha_test_function = s.alpha_test_function;
            p.logic_operation_enabled = s.logic_operation_enabled != 0;
            p.logic_operation = s.logic_operation;
            p.clip_distance_enable_mask = s.clip_distance_enable_mask as u8;
            p.fragment_depth_compare_clamp_mask = s.fragment_depth_compare_clamp_mask as u32;
            p.open_gl_mode_enabled = s.open_gl_mode_enabled != 0;
        }
        Ok(out)
}

/// `MTLTileRenderPipelineDescriptor`: the tile function, the colour attachment formats (0 for none), the sample count, whether
/// the threadgroup is the tile, the threadgroup limit (0 for the pipeline's own) and the buffers' mutability.
#[repr(C)]
pub struct NmbTilePipelineDescriptor {
    pub tile: *mut NmbFunction,
    pub formats: [u64; 8],
    pub samples: u64,
    pub threadgroup_matches_tile: u64,
    pub max_threads: u64,
    pub max_call_stack_depth: u64,
    pub adding_binary_functions: u64,
    pub mutability: [u64; 31],
    pub linked: *const *mut NmbFunction,
    pub linked_count: u64,
    pub private_linked: *const *mut NmbFunction,
    pub private_linked_count: u64,
    pub binary_linked: *const *mut NmbFunction,
    pub binary_linked_count: u64,
    pub preloaded: *const *mut NmbDynamicLibrary,
    pub preloaded_count: u64,
}

fn tile_descriptor(descriptor: *const NmbTilePipelineDescriptor) -> Result<TileRenderPipelineDescriptor, String> {
    let d = get(descriptor)?;
    let mut linked = LinkedFunctions::new();
    linked.functions = linked_list(d.linked, d.linked_count)?;
    linked.private_functions = linked_list(d.private_linked, d.private_linked_count)?;
    linked.binary_functions = linked_list(d.binary_linked, d.binary_linked_count)?;
    let tile = get(d.tile)?.0.function_descriptor()
        .with_linked(linked)
        .with_libraries(preloaded_list(d.preloaded, d.preloaded_count)?);
    let mut out = TileRenderPipelineDescriptor::new(StageSource::Function(tile));
    for (index, &format) in d.formats.iter().enumerate() {
        out.color_attachment_formats[index] = optional_format(format)?;
    }
    out.raster_sample_count = u32::try_from(d.samples.max(1)).map_err(e("tile sample count"))?;
    out.threadgroup_size_matches_tile_size = d.threadgroup_matches_tile != 0;
    out.max_total_threads_per_threadgroup = if d.max_threads == 0 { None } else { Some(u32::try_from(d.max_threads).map_err(e("tile max threads"))?) };
    out.max_call_stack_depth = u32::try_from(d.max_call_stack_depth.max(1)).map_err(e("tile stack depth"))?;
    out.support_adding_binary_functions = d.adding_binary_functions != 0;
    for (index, &mutability) in d.mutability.iter().enumerate() {
        if mutability != 0 {
            out.buffers.insert(index as u32, raw::<metal2vulkan::metal::Mutability>(mutability, "buffer mutability")?);
        }
    }
    Ok(out)
}

/// `newRenderPipelineStateWithTileDescriptor:options:reflection:error:` without reflection: a render pipeline state whose
/// tile function a render encoder dispatches per tile.
///
/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_tile_pipeline_new(device: *mut NmbDevice, descriptor: *const NmbTilePipelineDescriptor,
                                              options: *const NmbPipelineOptions) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_tile_render_pipeline_state(&tile_descriptor(descriptor)?, &resolved).map_err(e("tile pipeline"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

/// `tileWidth` and `tileHeight` of the encoder's pass, into the caller's two words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_tile_size(encoder: *mut NmbEncoder, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null tile size".into());
        }
        let r = render(encoder)?;
        let size = [r.tile_width().map_err(e("tile width"))?, r.tile_height().map_err(e("tile height"))?];
        // SAFETY: the header's two words.
        unsafe { std::slice::from_raw_parts_mut(out, 2) }.copy_from_slice(&size);
        Ok(true)
    })
}

/// `dispatchThreadsPerTile:`: `threads` is width, height, depth.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_dispatch_threads_per_tile(encoder: *mut NmbEncoder, threads: *const u64) -> bool {
    guard(false, || {
        render(encoder)?.dispatch_threads_per_tile(size(threads)?).map_err(e("dispatch threads per tile"))?;
        Ok(true)
    })
}

/// `dispatchThreadsPerTile:inRegion:`: `region` is the header's six words.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_dispatch_threads_per_tile_in_region(encoder: *mut NmbEncoder, threads: *const u64, region_words: *const u64)
                                                                 -> bool {
    guard(false, || {
        render(encoder)?
            .dispatch_threads_per_tile_in_region(size(threads)?, region(region_words)?, None)
            .map_err(e("dispatch threads per tile in region"))?;
        Ok(true)
    })
}

/// `setThreadgroupMemoryLength:offset:atIndex:` of a render encoder (the tile stage's threadgroup memory).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_threadgroup_memory_length(encoder: *mut NmbEncoder, length: u64, offset: u64, index: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_threadgroup_memory_length(length, offset, index).map_err(e("threadgroup memory length"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_release(pipeline: *mut NmbRenderPipeline) {
    release(pipeline)
}

/// Whether the pipeline's vertex function writes `[[point_size]]` (the runtime's
/// `RenderPipelineState::writes_point_size`). Apple's OpenGL ES renderer draws `GL_POINTS` only
/// with a pipeline whose reflection's `usageFlags` has bit 7 set; the frontend answers it from this.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_writes_point_size(pipeline: *const NmbRenderPipeline) -> bool {
    guard(false, || Ok(get(pipeline)?.0.writes_point_size()))
}

// ---- pipeline reflection ----

/// A pipeline's reflection, as the `reflection:` out-parameter of a pipeline's creation answers it, in JSON for the frontend's
/// MTLArgument/MTLBinding objects: Metal's raw enumeration values, and a buffer's struct, array, pointer and texture reference types
/// nested as Metal nests them. GFXBench's NGL engine (Aztec Ruins) finds every uniform's buffer offset and every texture's index in it.
pub struct NmbReflection(std::ffi::CString);

mod reflection_json {
    use metal2vulkan::reflection::{ArrayType, Binding, PointerType, StructType, TextureReferenceType};
    use std::fmt::Write;

    fn string(out: &mut String, s: &str) {
        out.push('"');
        for c in s.chars() {
            match c {
                '"' => out.push_str("\\\""),
                '\\' => out.push_str("\\\\"),
                c if (c as u32) < 0x20 => {
                    let _ = write!(out, "\\u{:04x}", c as u32);
                }
                c => out.push(c),
            }
        }
        out.push('"');
    }

    fn structure(out: &mut String, s: &StructType) {
        out.push_str("{\"members\":[");
        for (i, m) in s.members().iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str("{\"name\":");
            string(out, m.name());
            let _ = write!(out, ",\"offset\":{},\"dataType\":{},\"argumentIndex\":{}", m.offset(), m.data_type().as_raw(), m.argument_index());
            if let Some(t) = m.struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = m.array_type() {
                out.push_str(",\"array\":");
                array(out, t);
            }
            if let Some(t) = m.pointer_type() {
                out.push_str(",\"pointer\":");
                pointer(out, t);
            }
            if let Some(t) = m.texture_reference_type() {
                out.push_str(",\"texture\":");
                texture_reference(out, t);
            }
            out.push('}');
        }
        out.push_str("]}");
    }

    fn array(out: &mut String, a: &ArrayType) {
        let _ = write!(out, "{{\"elementType\":{},\"length\":{},\"stride\":{},\"argumentIndexStride\":{}", a.element_type().as_raw(),
                       a.array_length(), a.stride(), a.argument_index_stride());
        if let Some(t) = a.element_struct_type() {
            out.push_str(",\"struct\":");
            structure(out, t);
        }
        if let Some(t) = a.element_array_type() {
            out.push_str(",\"array\":");
            array(out, t);
        }
        if let Some(t) = a.element_pointer_type() {
            out.push_str(",\"pointer\":");
            pointer(out, t);
        }
        if let Some(t) = a.element_texture_reference_type() {
            out.push_str(",\"texture\":");
            texture_reference(out, t);
        }
        out.push('}');
    }

    fn pointer(out: &mut String, p: &PointerType) {
        let _ = write!(out, "{{\"elementType\":{},\"access\":{},\"alignment\":{},\"size\":{},\"argumentBuffer\":{}", p.element_type().as_raw(),
                       p.access().as_raw(), p.alignment(), p.data_size(), p.element_is_argument_buffer());
        if let Some(t) = p.element_struct_type() {
            out.push_str(",\"struct\":");
            structure(out, t);
        }
        if let Some(t) = p.element_array_type() {
            out.push_str(",\"array\":");
            array(out, t);
        }
        out.push('}');
    }

    fn texture_reference(out: &mut String, t: &TextureReferenceType) {
        let _ = write!(out, "{{\"dataType\":{},\"textureType\":{},\"access\":{},\"depth\":{}}}", t.texture_data_type().as_raw(),
                       t.texture_type().as_raw(), t.access().as_raw(), t.is_depth_texture());
    }

    fn binding(out: &mut String, b: &Binding) {
        out.push_str("{\"name\":");
        string(out, b.name());
        let _ = write!(out, ",\"type\":{},\"access\":{},\"index\":{},\"used\":{},\"argument\":{}", b.binding_type().as_raw(), b.access().as_raw(),
                       b.index(), b.is_used(), b.is_argument());
        if let Some(buffer) = b.buffer() {
            let _ = write!(out, ",\"buffer\":{{\"alignment\":{},\"size\":{},\"dataType\":{}", buffer.buffer_alignment(), buffer.buffer_data_size(),
                           buffer.buffer_data_type().as_raw());
            if let Some(t) = buffer.buffer_struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = buffer.buffer_pointer_type() {
                out.push_str(",\"pointer\":");
                pointer(out, t);
            }
            out.push('}');
        }
        if let Some(t) = b.threadgroup() {
            let _ = write!(out, ",\"threadgroup\":{{\"alignment\":{},\"size\":{}}}", t.threadgroup_memory_alignment(), t.threadgroup_memory_data_size());
        }
        if let Some(t) = b.texture() {
            let _ = write!(out, ",\"texture\":{{\"textureType\":{},\"dataType\":{},\"depth\":{},\"arrayLength\":{}}}", t.texture_type().as_raw(),
                           t.texture_data_type().as_raw(), t.is_depth_texture(), t.array_length());
        }
        out.push('}');
    }

    /// `"name":[binding,...]`.
    pub(super) fn stage(out: &mut String, name: &str, bindings: &[Binding]) {
        let _ = write!(out, "\"{name}\":[");
        for (i, b) in bindings.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            binding(out, b);
        }
        out.push(']');
    }
}

fn reflection_handle(json: String) -> Result<*mut NmbReflection, String> {
    Ok(boxed(NmbReflection(std::ffi::CString::new(json).map_err(|_| "a NUL in the reflection".to_string())?)))
}

/// The reflection of the render pipeline `descriptor` describes: `{"vertex":[...],"fragment":[...]}`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_reflection(descriptor: *const NmbRenderPipelineDescriptor) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        let budget = metal2vulkan::Budget::with_deadline(None);
        let reflection = render_descriptor(descriptor)?.reflection(&budget).map_err(e("render pipeline reflection"))?;
        let mut json = String::from("{");
        reflection_json::stage(&mut json, "vertex", reflection.vertex_bindings());
        json.push(',');
        reflection_json::stage(&mut json, "fragment", reflection.fragment_bindings());
        json.push('}');
        reflection_handle(json)
    })
}

/// The reflection of the compute pipeline `descriptor` describes: `{"bindings":[...]}`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_reflection(descriptor: *const NmbComputePipelineDescriptor) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        let budget = metal2vulkan::Budget::with_deadline(None);
        let reflection = compute_descriptor(descriptor)?.reflection(&budget).map_err(e("compute pipeline reflection"))?;
        let mut json = String::from("{");
        reflection_json::stage(&mut json, "bindings", reflection.bindings());
        json.push('}');
        reflection_handle(json)
    })
}

/// The reflection's JSON, valid until its release.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_json(reflection: *const NmbReflection) -> *const c_char {
    guard(std::ptr::null(), || Ok(get(reflection)?.0.as_ptr()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_release(reflection: *mut NmbReflection) {
    release(reflection)
}

// ---- binary archives ----

pub struct NmbBinaryArchive(BinaryArchive);

/// # Safety
/// `path` is null (an empty archive) or a C string naming the archive's file.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_binary_archive_new(device: *mut NmbDevice, path: *const c_char) -> *mut NmbBinaryArchive {
    guard(std::ptr::null_mut(), || {
        // SAFETY: the caller's contract.
        let url = (!path.is_null()).then(|| PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned()));
        let archive = get(device)?.0.new_binary_archive(&BinaryArchiveDescriptor::new(url)).map_err(e("binary archive"))?;
        Ok(boxed(NmbBinaryArchive(archive)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_release(archive: *mut NmbBinaryArchive) {
    release(archive)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_render(archive: *mut NmbBinaryArchive, descriptor: *const NmbRenderPipelineDescriptor) -> bool {
    guard(false, || {
        get(archive)?.0.add_render_pipeline_functions(&render_descriptor(descriptor)?).map_err(e("archive render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_compute(archive: *mut NmbBinaryArchive, function: *mut NmbFunction) -> bool {
    guard(false, || {
        let descriptor = ComputePipelineDescriptor::new(StageSource::Function(get(function)?.0.function_descriptor()));
        get(archive)?.0.add_compute_pipeline_functions(&descriptor).map_err(e("archive compute pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_compute_descriptor(archive: *mut NmbBinaryArchive, descriptor: *const NmbComputePipelineDescriptor) -> bool {
    guard(false, || {
        get(archive)?.0.add_compute_pipeline_functions(&compute_descriptor(descriptor)?).map_err(e("archive compute pipeline"))?;
        Ok(true)
    })
}

/// # Safety
/// `path` is a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_binary_archive_serialize(archive: *mut NmbBinaryArchive, path: *const c_char) -> bool {
    guard(false, || {
        if path.is_null() {
            return Err("null path".into());
        }
        // SAFETY: the caller's contract.
        let path = PathBuf::from(unsafe { CStr::from_ptr(path) }.to_string_lossy().into_owned());
        get(archive)?.0.serialize_to_url(&path).map_err(e("archive serialize"))?;
        Ok(true)
    })
}

#[repr(C)]
pub struct NmbSamplerDescriptor {
    pub min_filter: u64,
    pub mag_filter: u64,
    pub mip_filter: u64,
    pub s_address: u64,
    pub t_address: u64,
    pub r_address: u64,
    pub border_color: u64,
    pub normalized: u64,
    pub max_anisotropy: u64,
    pub compare: u64,
    pub lod_average: u64,
    pub lod_min: f32,
    pub lod_max: f32,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_sampler_new(device: *mut NmbDevice, descriptor: *const NmbSamplerDescriptor) -> *mut NmbSampler {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = SamplerDescriptor::new();
        out.min_filter = raw::<SamplerMinMagFilter>(d.min_filter, "min filter")?;
        out.mag_filter = raw::<SamplerMinMagFilter>(d.mag_filter, "mag filter")?;
        out.mip_filter = raw::<SamplerMipFilter>(d.mip_filter, "mip filter")?;
        out.s_address_mode = raw::<SamplerAddressMode>(d.s_address, "address mode")?;
        out.t_address_mode = raw::<SamplerAddressMode>(d.t_address, "address mode")?;
        out.r_address_mode = raw::<SamplerAddressMode>(d.r_address, "address mode")?;
        out.border_color = raw::<SamplerBorderColor>(d.border_color, "border color")?;
        out.normalized_coordinates = d.normalized != 0;
        out.max_anisotropy = d.max_anisotropy.max(1) as u32;
        out.compare_function = raw::<CompareFunction>(d.compare, "compare function")?;
        out.lod_average = d.lod_average != 0;
        out.lod_min_clamp = d.lod_min;
        out.lod_max_clamp = d.lod_max;
        Ok(boxed(NmbSampler(get(device)?.0.new_sampler_state(&out).map_err(e("sampler"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_sampler_release(sampler: *mut NmbSampler) {
    release(sampler)
}

#[repr(C)]
pub struct NmbStencil {
    pub compare: u64,
    pub failure: u64,
    pub depth_failure: u64,
    pub pass: u64,
    pub read_mask: u64,
    pub write_mask: u64,
}

#[repr(C)]
pub struct NmbDepthStencilDescriptor {
    pub compare: u64,
    pub write: u64,
    pub front: NmbStencil,
    pub back: NmbStencil,
}

fn stencil(s: &NmbStencil) -> Result<StencilDescriptor, String> {
    let mut out = StencilDescriptor::default();
    out.stencil_compare_function = raw::<CompareFunction>(s.compare, "stencil compare")?;
    out.stencil_failure_operation = raw::<StencilOperation>(s.failure, "stencil operation")?;
    out.depth_failure_operation = raw::<StencilOperation>(s.depth_failure, "stencil operation")?;
    out.depth_stencil_pass_operation = raw::<StencilOperation>(s.pass, "stencil operation")?;
    out.read_mask = s.read_mask as u32;
    out.write_mask = s.write_mask as u32;
    Ok(out)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_depth_stencil_new(device: *mut NmbDevice, descriptor: *const NmbDepthStencilDescriptor) -> *mut NmbDepthStencil {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = DepthStencilDescriptor::default();
        out.depth_compare_function = raw::<CompareFunction>(d.compare, "depth compare")?;
        out.depth_write_enabled = d.write != 0;
        out.front_face_stencil = stencil(&d.front)?;
        out.back_face_stencil = stencil(&d.back)?;
        Ok(boxed(NmbDepthStencil(get(device)?.0.new_depth_stencil_state(&out).map_err(e("depth/stencil state"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_depth_stencil_release(state: *mut NmbDepthStencil) {
    release(state)
}

// ---- queues and command buffers ----

pub struct NmbQueue(CommandQueue);
pub struct NmbCommandBuffer(CommandBuffer);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_new(device: *mut NmbDevice) -> *mut NmbQueue {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbQueue(get(device)?.0.new_command_queue().map_err(e("queue"))?))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_release(queue: *mut NmbQueue) {
    release(queue)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_new(queue: *mut NmbQueue) -> *mut NmbCommandBuffer {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbCommandBuffer(get(queue)?.0.command_buffer().map_err(e("command buffer"))?))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_release(command_buffer: *mut NmbCommandBuffer) {
    release(command_buffer)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_uses_buffer(command_buffer: *const NmbCommandBuffer, buffer: *const NmbBuffer) -> i32 {
    guard(-1, || {
        let used = get(command_buffer)?.0.used_resources();
        // A discarded buffer is in no command buffer's work: one that named it held it until it completed.
        Ok(get(buffer)?.0.peek().map_or(0, |buffer| i32::from(used.references_resource(buffer.as_resource()))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_uses_texture(command_buffer: *const NmbCommandBuffer, texture: *const NmbTexture) -> i32 {
    guard(-1, || {
        let used = get(command_buffer)?.0.used_resources();
        Ok(get(texture)?.0.peek().map_or(0, |texture| i32::from(used.references_resource(texture.as_resource()))))
    })
}

struct Context(*mut c_void);
// SAFETY: the context is the caller's, handed back on the runtime's thread as the header states.
unsafe impl Send for Context {}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_on_completed(command_buffer: *mut NmbCommandBuffer, handler: Option<extern "C" fn(*mut c_void)>,
                                                  context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        get(command_buffer)?.0.add_completed_handler(Box::new(move |_| {
            let context = context;
            handler(context.0)
        })).map_err(e("completed handler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_on_scheduled(command_buffer: *mut NmbCommandBuffer, handler: Option<extern "C" fn(*mut c_void)>,
                                                  context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        get(command_buffer)?.0.add_scheduled_handler(Box::new(move |_| {
            let context = context;
            handler(context.0)
        })).map_err(e("scheduled handler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_track_scanout_submission(command_buffer: *const NmbCommandBuffer) -> bool {
    guard(false, || {
        get(command_buffer)?.0.track_scanout_submission();
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_command_buffer_scanout_submission_signal(
    command_buffer: *const NmbCommandBuffer,
    out: *mut u64,
) -> bool {
    guard(false, || {
        if out.is_null() {
            return Ok(false);
        }
        let Some(signal) = get(command_buffer)?.0.scanout_submission_signal() else {
            return Ok(false);
        };
        // SAFETY: the caller provides storage for three writable u64 values.
        unsafe { std::ptr::copy_nonoverlapping(signal.as_ptr(), out, signal.len()) };
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait_scheduled(command_buffer: *mut NmbCommandBuffer) -> bool {
    guard(false, || {
        get(command_buffer)?.0.wait_until_scheduled().map_err(e("wait scheduled"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_commit(command_buffer: *mut NmbCommandBuffer) -> bool {
    let began = TIMING_LOG.get().map(|_| std::time::Instant::now());
    let result = guard(false, || {
        // The committing thread submits where no other pass is under way, with no wake of the scheduler thread between commit and GPU.
        let command_buffer = &get(command_buffer)?.0;
        if flow_bits() & 2 != 0 {
            command_buffer.commit_and_submit().map_err(e("commit"))?;
        } else {
            command_buffer.commit().map_err(e("commit"))?;
        }
        Ok(true)
    });
    if let Some(began) = began {
        let nanos = began.elapsed().as_nanos().min(u64::MAX as u128) as u64;
        if nanos >= 8_000_000 {
            note_encoder_timing(&format!("command_buffer={command_buffer:p} commit_us={} accepted={result}", nanos / 1000));
        }
    }
    result
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait(command_buffer: *mut NmbCommandBuffer, timeout_ms: u64) -> i32 {
    guard(-1, || {
        let command_buffer = &get(command_buffer)?.0;
        if timeout_ms == 0 {
            command_buffer.wait_until_completed().map_err(e("wait"))?;
            return Ok(0);
        }
        Ok(if command_buffer.wait_until_completed_for(Duration::from_millis(timeout_ms)).is_ok() { 0 } else { 1 })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_status(command_buffer: *const NmbCommandBuffer) -> u64 {
    guard(5, || {
        Ok(get(command_buffer)?.0.status().raw())
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_error(command_buffer: *const NmbCommandBuffer, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let cb = &get(command_buffer)?.0;
        let description = cb.error_description().or_else(|| cb.error().map(|error| format!("{error:?}")));
        Ok(description.map_or(0, |text| copy_out(&text, out, size)))
    })
}

// Preserve the runtime's distinction between Metal failures and translation refusals.
// In particular, DeviceLost must reach clients as MTLCommandBufferErrorDeviceRemoved.
fn metal_command_buffer_error_code(error: Option<CommandBufferError>) -> u64 {
    error.filter(|error| error.origin() == FailureOrigin::Metal).map_or(0, |error| error.metal_code())
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_metal_error_code(command_buffer: *const NmbCommandBuffer) -> u64 {
    guard(0, || Ok(metal_command_buffer_error_code(get(command_buffer)?.0.error())))
}

#[cfg(test)]
mod command_buffer_error_tests {
    use super::*;

    #[test]
    fn metal_errors_keep_their_codes_and_runtime_refusals_keep_their_domain() {
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::DeviceLost)), 11);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::PageFault)), 3);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::OutOfMemory)), 8);
        assert_eq!(metal_command_buffer_error_code(Some(CommandBufferError::Refused)), 0);
        assert_eq!(metal_command_buffer_error_code(None), 0);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_gpu_time(command_buffer: *const NmbCommandBuffer, end: bool) -> f64 {
    guard(0.0, || {
        let command_buffer = &get(command_buffer)?.0;
        let time = if end { command_buffer.gpu_end_time() } else { command_buffer.gpu_start_time() };
        time.map_err(e("GPU time"))
    })
}

/// Return calibrated hardware GPU start/end timestamps in monotonic nanoseconds (`out[0] = start`, `out[1] = end`).
///
/// # Safety
/// `out` holds two writable 64-bit words.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_command_buffer_gpu_time_nanos(
    command_buffer: *const NmbCommandBuffer,
    out: *mut [u64; 2],
) -> bool {
    guard(false, || {
        // SAFETY: caller supplies two writable u64 words.
        let out = unsafe { out.as_mut() }.ok_or("null GPU time nanos")?;
        let cb = &get(command_buffer)?.0;
        let scanout = cb.scanout_timing_nanos();
        if scanout[2] > 0 && scanout[3] >= scanout[2] {
            *out = [scanout[2], scanout[3]];
            return Ok(true);
        }
        let start = cb.gpu_start_time().map_err(e("GPU start time"))?;
        let end = cb.gpu_end_time().map_err(e("GPU end time"))?;
        if start > 0.0 && end >= start {
            let s = (start * 1e9).round() as u64;
            let e_ns = ((end * 1e9).round() as u64).max(s);
            *out = [s, e_ns];
            return Ok(true);
        }
        Ok(false)
    })
}

fn read_host_clock(clock: libc::clockid_t) -> u64 {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: `ts` is a valid writable timespec.
    if unsafe { libc::clock_gettime(clock, &mut ts) } == 0 {
        (ts.tv_sec as u64).saturating_mul(1_000_000_000).saturating_add(ts.tv_nsec as u64)
    } else {
        0
    }
}

fn read_host_base_nanos() -> u64 {
    #[cfg(target_os = "macos")]
    {
        read_host_clock(libc::CLOCK_UPTIME_RAW)
    }
    #[cfg(not(target_os = "macos"))]
    {
        read_host_clock(libc::CLOCK_MONOTONIC_RAW)
    }
}

fn signed_tick_delta(to: u64, from: u64, valid_bits: u32) -> i64 {
    if valid_bits == 0 || valid_bits >= 64 {
        return to.wrapping_sub(from) as i64;
    }
    let modulus = 1u64 << valid_bits;
    let diff = to.wrapping_sub(from) & (modulus - 1);
    if diff >= modulus / 2 {
        diff as i64 - modulus as i64
    } else {
        diff as i64
    }
}

#[repr(C)]
struct VkCalibratedTimestampInfo {
    s_type: i32,
    p_next: *const c_void,
    time_domain: i32,
}

static GPU_TS_ANCHOR: std::sync::Mutex<Option<(u64, u64)>> = std::sync::Mutex::new(None);

/// Sample CPU and GPU hardware timestamps simultaneously in monotonic nanoseconds, aligned to the runtime's GPU clock base.
///
/// # Safety
/// `cpu_ns` and `gpu_ns` are nullable or writable pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_sample_timestamps(
    device: *const NmbDevice,
    cpu_ns: *mut u64,
    gpu_ns: *mut u64,
) -> bool {
    guard(false, || {
        let dev = &get(device)?.0;
        let host_now = read_host_base_nanos();
        let mut gpu_now = host_now;

        let pfn = dev
            .device_proc_addr(c"vkGetCalibratedTimestampsKHR")
            .or_else(|| dev.device_proc_addr(c"vkGetCalibratedTimestampsEXT"));
        if let Some(pfn) = pfn {
            type GetCalibrated = unsafe extern "system" fn(
                u64,
                u32,
                *const VkCalibratedTimestampInfo,
                *mut u64,
                *mut u64,
            ) -> i32;
            // SAFETY: Vulkan device handles stay live for the duration of `dev.raw()`'s borrow; `pfn` matches the KHR/EXT ABI.
            let (vk_dev, period, valid_bits) = unsafe {
                let raw = dev.raw();
                let props = raw.instance.get_physical_device_properties(raw.physical_device);
                let qf = raw.instance.get_physical_device_queue_family_properties(raw.physical_device);
                let bits = qf.get(raw.queue_family as usize).map_or(48, |q| q.timestamp_valid_bits).min(64);
                let vk_dev: u64 = std::mem::transmute(raw.device.handle());
                (vk_dev, f64::from(props.limits.timestamp_period), bits)
            };
            if period > 0.0 && period.is_finite() {
                // VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR = 1000184000, DEVICE = 0, MONOTONIC_RAW = 2, MONOTONIC = 1
                let get_calibrated: GetCalibrated = unsafe { std::mem::transmute(pfn) };
                let mut timestamps = [0u64; 2];
                let mut max_dev = 0u64;
                let mut ok_domain = 0i32;
                for domain in [2i32, 1i32] {
                    let infos = [
                        VkCalibratedTimestampInfo { s_type: 1000184000, p_next: std::ptr::null(), time_domain: 0 },
                        VkCalibratedTimestampInfo { s_type: 1000184000, p_next: std::ptr::null(), time_domain: domain },
                    ];
                    // SAFETY: valid Vulkan device and properly initialized KHR/EXT info structs.
                    if unsafe { get_calibrated(vk_dev, 2, infos.as_ptr(), timestamps.as_mut_ptr(), &mut max_dev) } == 0 {
                        ok_domain = domain;
                        break;
                    }
                }
                if ok_domain != 0 {
                    let gpu_ticks = timestamps[0];
                    let domain_host = timestamps[1];
                    let aligned_host = if cfg!(target_os = "macos") || ok_domain == 1 {
                        let c_id = if ok_domain == 2 { libc::CLOCK_MONOTONIC_RAW } else { libc::CLOCK_MONOTONIC };
                        let d_now = read_host_clock(c_id);
                        let b_now = read_host_base_nanos();
                        let shifted = i128::from(domain_host) + (i128::from(b_now) - i128::from(d_now));
                        u64::try_from(shifted.max(1)).unwrap_or(b_now)
                    } else {
                        domain_host
                    };
                    if let Ok(mut anchor) = GPU_TS_ANCHOR.lock() {
                        gpu_now = match *anchor {
                            Some((ref_ticks, ref_host)) => {
                                let delta_ticks = signed_tick_delta(gpu_ticks, ref_ticks, valid_bits);
                                let placed = i128::from(ref_host) + (delta_ticks as f64 * period).round() as i128;
                                if placed > 0 && placed.abs_diff(i128::from(aligned_host)) <= 50_000_000 {
                                    placed as u64
                                } else {
                                    *anchor = Some((gpu_ticks, aligned_host));
                                    aligned_host
                                }
                            }
                            None => {
                                *anchor = Some((gpu_ticks, aligned_host));
                                aligned_host
                            }
                        };
                    }
                }
            }
        }

        // SAFETY: caller pointers are valid when non-null.
        if !cpu_ns.is_null() {
            unsafe { *cpu_ns = host_now; }
        }
        if !gpu_ns.is_null() {
            unsafe { *gpu_ns = gpu_now; }
        }
        Ok(host_now > 0 && gpu_now > 0)
    })
}

/// Return the runtime's existing command-buffer timestamps without new GPU work or waits.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_command_buffer_scanout_timing(
    command_buffer: *const NmbCommandBuffer,
    out: *mut [u64; 5],
) -> bool {
    guard(false, || {
        // SAFETY: the caller supplies one writable five-word array.
        let out = unsafe { out.as_mut() }.ok_or("null scanout timing")?;
        *out = get(command_buffer)?.0.scanout_timing_nanos();
        Ok(true)
    })
}

// ---- events and fences ----

pub enum NmbEvent {
    Event(Event),
    Shared(SharedEvent),
}
pub struct NmbFence(Fence);

impl NmbEvent {
    fn as_ref(&self) -> EventRef<'_> {
        match self {
            NmbEvent::Event(e) => EventRef::Event(e),
            NmbEvent::Shared(s) => EventRef::Shared(s),
        }
    }
}

fn shared<'a>(event: *const NmbEvent) -> Result<&'a SharedEvent, String> {
    match get(event)? {
        NmbEvent::Shared(s) => Ok(s),
        NmbEvent::Event(_) => Err("not a shared event".into()),
    }
}

/// One listener thread for every notification of this process (Metal's listener only names the queue a block runs on; the frontend
/// forwards to it).
fn listener() -> Result<&'static SharedEventListener, String> {
    static LISTENER: std::sync::OnceLock<Result<SharedEventListener, String>> = std::sync::OnceLock::new();
    LISTENER.get_or_init(|| Ok(SharedEventListener::new())).as_ref().map_err(|why: &String| why.clone())
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_event_new(device: *mut NmbDevice, is_shared: bool) -> *mut NmbEvent {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        Ok(boxed(if is_shared {
            NmbEvent::Shared(device.new_shared_event().map_err(e("shared event"))?)
        } else {
            NmbEvent::Event(device.new_event().map_err(e("event"))?)
        }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_new_direct(device: *mut NmbDevice) -> *mut NmbEvent {
    guard(std::ptr::null_mut(), || {
        let device = &get(device)?.0;
        Ok(boxed(NmbEvent::Shared(
            device.new_direct_shared_event().map_err(e("direct shared event"))?,
        )))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_raw_vk(event: *const NmbEvent, vk_device: *mut u64, vk_semaphore: *mut u64) -> bool {
    guard(false, || {
        if vk_device.is_null() || vk_semaphore.is_null() {
            return Err("null output".into());
        }
        let Some((dev, sem)) = shared(event)?.raw_vk_handles() else {
            return Ok(false);
        };
        unsafe {
            *vk_device = dev;
            *vk_semaphore = sem;
        }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_event_release(event: *mut NmbEvent) {
    release(event)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_value(event: *const NmbEvent) -> u64 {
    guard(0, || Ok(shared(event)?.signaled_value()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_set_value(event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        shared(event)?.set_signaled_value(value);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_wait(event: *mut NmbEvent, value: u64, timeout_ms: u64) -> bool {
    guard(false, || Ok(shared(event)?.wait_until_signaled_value(value, Duration::from_millis(timeout_ms))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_shared_event_notify(event: *mut NmbEvent, value: u64, handler: Option<extern "C" fn(*mut c_void, u64)>,
                                          context: *mut c_void) -> bool {
    guard(false, || {
        let handler = handler.ok_or("null handler")?;
        let context = Context(context);
        shared(event)?.notify_listener(listener()?, value, Box::new(move |_, reached| {
            let context = context;
            handler(context.0, reached)
        }));
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_signal_event(command_buffer: *mut NmbCommandBuffer, event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        get(command_buffer)?.0.encode_signal_event(get(event)?.as_ref(), value).map_err(e("signal event"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_wait_event(command_buffer: *mut NmbCommandBuffer, event: *mut NmbEvent, value: u64) -> bool {
    guard(false, || {
        get(command_buffer)?.0.encode_wait_for_event(get(event)?.as_ref(), value).map_err(e("wait for event"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_fence_new(device: *mut NmbDevice) -> *mut NmbFence {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbFence(get(device)?.0.new_fence()))))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_fence_release(fence: *mut NmbFence) {
    release(fence)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_update_fence(encoder: *mut NmbEncoder, fence: *mut NmbFence, stages: u64) -> bool {
    guard(false, || {
        let fence = &get(fence)?.0;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.update_fence(fence),
            NmbEncoder::Blit(b) => b.update_fence(fence),
            NmbEncoder::Render(r) => r.update_fence(fence, raw::<RenderStages>(stages, "render stages")?),
        }
        .map_err(e("update fence"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_wait_fence(encoder: *mut NmbEncoder, fence: *mut NmbFence, stages: u64) -> bool {
    guard(false, || {
        let fence = &get(fence)?.0;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.wait_for_fence(fence),
            NmbEncoder::Blit(b) => b.wait_for_fence(fence),
            NmbEncoder::Render(r) => r.wait_for_fence(fence, raw::<RenderStages>(stages, "render stages")?),
        }
        .map_err(e("wait for fence"))?;
        Ok(true)
    })
}

// ---- encoders ----

pub enum NmbEncoder {
    Compute(ComputeCommandEncoder),
    Render(RenderCommandEncoder),
    Blit(BlitCommandEncoder),
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_encoder_new(command_buffer: *mut NmbCommandBuffer) -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbEncoder::Compute(get(command_buffer)?.0.compute_command_encoder().map_err(e("compute encoder"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_encoder_new_with_dispatch_type(command_buffer: *mut NmbCommandBuffer, dispatch_type: u64) -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbEncoder::Compute(
            get(command_buffer)?.0.compute_command_encoder_with_raw_dispatch_type(dispatch_type).map_err(e("compute encoder"))?
        )))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_encoder_new(command_buffer: *mut NmbCommandBuffer) -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || Ok(boxed(NmbEncoder::Blit(get(command_buffer)?.0.blit_command_encoder().map_err(e("blit encoder"))?))))
}

#[repr(C)]
pub struct NmbPassAttachment {
    pub texture: *mut NmbTexture,
    pub level: u64,
    pub slice: u64,
    pub depth_plane: u64,
    pub load: u64,
    pub store: u64,
    pub clear: [f64; 4],
    pub resolve_texture: *mut NmbTexture,
    pub resolve_level: u64,
    pub resolve_slice: u64,
    pub resolve_depth_plane: u64,
    pub resolve_filter: u64,
}

#[repr(C)]
pub struct NmbRenderPassDescriptor {
    pub colors: [NmbPassAttachment; 8],
    pub depth: NmbPassAttachment,
    pub stencil: NmbPassAttachment,
    pub width: u64,
    pub height: u64,
    pub array_length: u64,
    pub samples: u64,
    pub visibility: *const NmbBuffer,
    /// `tileWidth`, `tileHeight`, `imageblockSampleLength` and `threadgroupMemoryLength` of the pass (0 for Metal's defaults).
    pub tile_width: u64,
    pub tile_height: u64,
    pub imageblock_sample_length: u64,
    pub threadgroup_memory_length: u64,
    pub rate_map: *const NmbRateMap,
}

fn texture_of(a: &NmbPassAttachment) -> Result<Option<Texture>, String> {
    if a.texture.is_null() { Ok(None) } else { Ok(Some(get(a.texture)?.0.live()?.clone())) }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_encoder_new(command_buffer: *mut NmbCommandBuffer, descriptor: *const NmbRenderPassDescriptor)
                                         -> *mut NmbEncoder {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut pass = RenderPassDescriptor::new();
        for (slot, a) in pass.color_attachments.iter_mut().zip(d.colors.iter()) {
            slot.texture = texture_of(a)?;
            slot.resolve_texture = optional(a.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
            slot.resolve_level = a.resolve_level;
            slot.resolve_slice = a.resolve_slice;
            slot.resolve_depth_plane = a.resolve_depth_plane;
            slot.level = a.level;
            slot.slice = a.slice;
            slot.depth_plane = a.depth_plane;
            slot.load_action = LoadAction::from_raw(a.load).map_err(e("load action"))?;
            slot.store_action = StoreAction::from_raw(a.store).map_err(e("store action"))?;
            slot.clear_color = ClearColor::new(a.clear[0], a.clear[1], a.clear[2], a.clear[3]);
        }
        let depth = &mut pass.depth_attachment;
        depth.texture = texture_of(&d.depth)?;
        depth.resolve_texture = optional(d.depth.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
        depth.resolve_level = d.depth.resolve_level;
        depth.resolve_slice = d.depth.resolve_slice;
        depth.resolve_depth_plane = d.depth.resolve_depth_plane;
        depth.depth_resolve_filter = MultisampleDepthResolveFilter::from_raw(d.depth.resolve_filter).map_err(e("depth resolve filter"))?;
        depth.level = d.depth.level;
        depth.slice = d.depth.slice;
        depth.depth_plane = d.depth.depth_plane;
        depth.load_action = LoadAction::from_raw(d.depth.load).map_err(e("load action"))?;
        depth.store_action = StoreAction::from_raw(d.depth.store).map_err(e("store action"))?;
        depth.clear_depth = d.depth.clear[0];
        let stencil = &mut pass.stencil_attachment;
        stencil.texture = texture_of(&d.stencil)?;
        stencil.resolve_texture = optional(d.stencil.resolve_texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?;
        stencil.resolve_level = d.stencil.resolve_level;
        stencil.resolve_slice = d.stencil.resolve_slice;
        stencil.resolve_depth_plane = d.stencil.resolve_depth_plane;
        stencil.stencil_resolve_filter = MultisampleStencilResolveFilter::from_raw(d.stencil.resolve_filter).map_err(e("stencil resolve filter"))?;
        stencil.level = d.stencil.level;
        stencil.slice = d.stencil.slice;
        stencil.depth_plane = d.stencil.depth_plane;
        stencil.load_action = LoadAction::from_raw(d.stencil.load).map_err(e("load action"))?;
        stencil.store_action = StoreAction::from_raw(d.stencil.store).map_err(e("store action"))?;
        stencil.clear_stencil = d.stencil.clear[0] as u32;
        pass.render_target_width = d.width;
        pass.render_target_height = d.height;
        pass.render_target_array_length = d.array_length;
        pass.default_raster_sample_count = d.samples;
        pass.tile_width = d.tile_width;
        pass.tile_height = d.tile_height;
        pass.imageblock_sample_length = d.imageblock_sample_length;
        pass.threadgroup_memory_length = d.threadgroup_memory_length;
        if !d.visibility.is_null() {
            pass.visibility_result_buffer = Some(get(d.visibility)?.0.live()?.clone());
        }
        if !d.rate_map.is_null() {
            pass.rasterization_rate_map = Some(get(d.rate_map)?.0.clone());
        }
        let encoder = get(command_buffer)?.0.render_command_encoder(&pass).map_err(e("render encoder"))?;
        Ok(boxed(NmbEncoder::Render(encoder)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_end(encoder: *mut NmbEncoder) -> bool {
    guard(false, || {
        if encoder.is_null() {
            return Err("null encoder".into());
        }
        // SAFETY: from `boxed`; ending releases it.
        let encoder = unsafe { Box::from_raw(encoder) };
        match *encoder {
            NmbEncoder::Compute(c) => c.end_encoding(),
            NmbEncoder::Render(r) => r.end_encoding(),
            NmbEncoder::Blit(b) => b.end_encoding(),
        }
        .map_err(e("end encoding"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_discard(encoder: *mut NmbEncoder) {
    release(encoder)
}

fn compute<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut ComputeCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Compute(c) => Ok(c),
        _ => Err("not a compute encoder".into()),
    }
}

fn render<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut RenderCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Render(r) => Ok(r),
        _ => Err("not a render encoder".into()),
    }
}

fn blit<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut BlitCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Blit(b) => Ok(b),
        _ => Err("not a blit encoder".into()),
    }
}

fn optional<'a, T>(handle: *const T) -> Result<Option<&'a T>, String> {
    if handle.is_null() { Ok(None) } else { get(handle).map(Some) }
}

const COMPUTE: u32 = 0;
const VERTEX: u32 = 1;
const FRAGMENT: u32 = 2;
/// The tile stage of a render encoder (`setTileBuffer:` and its kin).
const TILE: u32 = 3;
/// The object and mesh stages of a render encoder (`setObject*` / `setMesh*`).
const OBJECT: u32 = 4;
const MESH: u32 = 5;

fn bad_stage(stage: u32) -> String {
    format!("stage {stage} does not fit this encoder")
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer(encoder: *mut NmbEncoder, stage: u32, buffer: *mut NmbBuffer, offset: u64, index: u32) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|b| b.0.live()).transpose()?;
        let buffer = buffer.as_deref();
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), OBJECT) => r.set_object_buffer(buffer, offset, index),
            (NmbEncoder::Render(r), MESH) => r.set_mesh_buffer(buffer, offset, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer_offset(encoder: *mut NmbEncoder, stage: u32, offset: u64, index: u32) -> bool {
    guard(false, || {
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer_offset(offset, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_buffer_offset(offset, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_buffer_offset(offset, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_buffer_offset(offset, index),
            (NmbEncoder::Render(r), OBJECT) => r.set_object_buffer_offset(offset, index),
            (NmbEncoder::Render(r), MESH) => r.set_mesh_buffer_offset(offset, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set buffer offset"))?;
        Ok(true)
    })
}

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_encoder_set_bytes(encoder: *mut NmbEncoder, stage: u32, bytes: *const c_void, length: usize, index: u32)
                                               -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        // SAFETY: the caller's contract.
        let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length) };
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_bytes(bytes, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_bytes(bytes, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_bytes(bytes, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_bytes(bytes, index),
            (NmbEncoder::Render(r), OBJECT) => r.set_object_bytes(bytes, index),
            (NmbEncoder::Render(r), MESH) => r.set_mesh_bytes(bytes, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set bytes"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_texture(encoder: *mut NmbEncoder, stage: u32, texture: *mut NmbTexture, index: u32) -> bool {
    guard(false, || {
        let texture = optional(texture)?.map(|t| t.0.slot()).transpose()?;
        let texture = texture.as_deref();
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_texture(texture, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_texture(texture, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_texture(texture, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_texture(texture, index),
            (NmbEncoder::Render(r), OBJECT) => r.set_object_texture(texture, index),
            (NmbEncoder::Render(r), MESH) => r.set_mesh_texture(texture, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_sampler(encoder: *mut NmbEncoder, stage: u32, sampler: *mut NmbSampler, index: u32) -> bool {
    guard(false, || {
        let sampler = optional(sampler)?.map(|s| &s.0);
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_sampler_state(sampler, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_sampler_state(sampler, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_sampler_state(sampler, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_sampler_state(sampler, index),
            (NmbEncoder::Render(r), OBJECT) => r.set_object_sampler_state(sampler, index),
            (NmbEncoder::Render(r), MESH) => r.set_mesh_sampler_state(sampler, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set sampler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_set_pipeline(encoder: *mut NmbEncoder, pipeline: *mut NmbComputePipeline) -> bool {
    guard(false, || {
        compute(encoder)?.set_compute_pipeline_state(&get(pipeline)?.0).map_err(e("compute pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_set_threadgroup_memory(encoder: *mut NmbEncoder, length: u32, index: u32) -> bool {
    guard(false, || {
        compute(encoder)?.set_threadgroup_memory_length(length, index).map_err(e("threadgroup memory"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_set_imageblock_size(encoder: *mut NmbEncoder, width: u64, height: u64) -> bool {
    guard(false, || {
        compute(encoder)?.set_imageblock_size(width, height).map_err(e("imageblock size"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_dispatch(encoder: *mut NmbEncoder, size: *const u64, per_group: *const u64, threads: bool) -> bool {
    guard(false, || {
        let (s, g) = (triple(size)?, triple(per_group)?);
        let (s, g) = (Size::new(s[0], s[1], s[2]), Size::new(g[0], g[1], g[2]));
        let c = compute(encoder)?;
        if threads { c.dispatch_threads(s, g) } else { c.dispatch_threadgroups(s, g) }.map_err(e("dispatch"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_dispatch_indirect(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, offset: u64, per_group: *const u64) -> bool {
    guard(false, || {
        let g = triple(per_group)?;
        compute(encoder)?.dispatch_threadgroups_indirect(&*get(buffer)?.0.live()?, offset, Size::new(g[0], g[1], g[2]))
            .map_err(e("indirect dispatch"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_memory_barrier_scope(encoder: *mut NmbEncoder, scope: u64) -> bool {
    guard(false, || {
        let scope = raw::<BarrierScope>(scope, "barrier scope")?;
        compute(encoder)?.memory_barrier_with_scope(scope);
        Ok(true)
    })
}

/// `memoryBarrierWithResources:count:` on a compute encoder.
///
/// # Safety
/// `kinds` and `resources` point to `count` valid entries (kinds: 0 buffer, 1 texture, 2 ICB).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_compute_memory_barrier_resources(encoder: *mut NmbEncoder, kinds: *const u32,
                                                              resources: *const *mut c_void, count: usize) -> bool {
    guard(false, || {
        if count == 0 {
            return Ok(true);
        }
        if kinds.is_null() || resources.is_null() {
            return Err("null barrier resources".into());
        }
        enum Held<'a> {
            Buffer(crate::purge::Live<'a, Buffer>),
            Texture(crate::purge::Live<'a, Texture>),
            Icb(&'a IndirectCommandBuffer),
        }
        // SAFETY: the caller provides `count` entries in both arrays.
        let (kinds, resources) = unsafe {
            (std::slice::from_raw_parts(kinds, count), std::slice::from_raw_parts(resources, count))
        };
        let mut held = Vec::with_capacity(count);
        for (&kind, &ptr) in kinds.iter().zip(resources.iter()) {
            match kind {
                0 => held.push(Held::Buffer(get(ptr as *const NmbBuffer)?.0.live()?)),
                1 => held.push(Held::Texture(get(ptr as *const NmbTexture)?.0.slot()?)),
                2 => held.push(Held::Icb(&get(ptr as *const NmbIcb)?.0)),
                _ => return Err(format!("barrier resource kind {kind} is invalid")),
            }
        }
        let refs: Vec<ResourceRef<'_>> = held.iter().map(|item| match item {
            Held::Buffer(b) => ResourceRef::Buffer(b),
            Held::Texture(t) => ResourceRef::Texture(t),
            Held::Icb(i) => ResourceRef::IndirectCommandBuffer(i),
        }).collect();
        compute(encoder)?.memory_barrier_with_resources(&refs).map_err(e("memory barrier with resources"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_pipeline(encoder: *mut NmbEncoder, pipeline: *mut NmbRenderPipeline) -> bool {
    guard(false, || {
        render(encoder)?.set_render_pipeline_state(&get(pipeline)?.0).map_err(e("render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_stencil(encoder: *mut NmbEncoder, state: *mut NmbDepthStencil) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_stencil_state(optional(state)?.map(|s| &s.0)).map_err(e("depth/stencil state"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_viewport(encoder: *mut NmbEncoder, viewport: *const f64) -> bool {
    guard(false, || {
        if viewport.is_null() {
            return Err("null viewport".into());
        }
        // SAFETY: the header's six values.
        let v = unsafe { std::slice::from_raw_parts(viewport, 6) };
        render(encoder)?.set_viewport(Viewport::new(v[0], v[1], v[2], v[3], v[4], v[5])).map_err(e("viewport"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_scissor(encoder: *mut NmbEncoder, rect: *const u64) -> bool {
    guard(false, || {
        if rect.is_null() {
            return Err("null scissor".into());
        }
        // SAFETY: the header's four values.
        let r = unsafe { std::slice::from_raw_parts(rect, 4) };
        render(encoder)?.set_scissor_rect(ScissorRect::new(r[0], r[1], r[2], r[3])).map_err(e("scissor"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_raster(encoder: *mut NmbEncoder, cull_mode: u64, winding: u64, fill_mode: u64) -> bool {
    guard(false, || {
        let r = render(encoder)?;
        r.set_cull_mode(raw::<CullMode>(cull_mode, "cull mode")?);
        r.set_front_facing_winding(raw::<Winding>(winding, "winding")?);
        r.set_triangle_fill_mode(raw::<TriangleFillMode>(fill_mode, "fill mode")?).map_err(e("fill mode"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_stencil_reference(encoder: *mut NmbEncoder, front: u32, back: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_stencil_reference_values(front, back);
        Ok(true)
    })
}

/// `setColorStoreAction:atIndex:` (which 0, index), `setDepthStoreAction:` (1), `setStencilStoreAction:` (2): the store action of an
/// attachment the pass named with `MTLStoreActionUnknown`, decided before `endEncoding`. Apple's OpenGL ES renderer opens every pass
/// that way; without this the attachment was never stored and every GL frame read back black.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_store_action(encoder: *mut NmbEncoder, which: u32, index: u32, action: u64) -> bool {
    guard(false, || {
        let action = StoreAction::from_raw(action).map_err(e("store action"))?;
        let encoder = render(encoder)?;
        match which {
            0 => encoder.set_color_store_action(action, index).map_err(e("colour store action"))?,
            1 => encoder.set_depth_store_action(action).map_err(e("depth store action"))?,
            _ => encoder.set_stencil_store_action(action).map_err(e("stencil store action"))?,
        }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_depth_bias(encoder: *mut NmbEncoder, bias: f32, slope_scale: f32, clamp: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_depth_bias(bias, slope_scale, clamp).map_err(e("depth bias"))?;
        Ok(true)
    })
}

/// SPI `setLineWidth:`: the runtime accepts Metal's default width of 1 and refuses any other (Apple's wide-line rule is unmeasured).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_line_width(encoder: *mut NmbEncoder, width: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_line_width(width).map_err(e("line width"))?;
        Ok(true)
    })
}

/// SPI `setProvokingVertexMode:`: 0 takes a primitive's flat inputs from its first vertex, 1 from its last (OpenGL's default).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_provoking_vertex_mode(encoder: *mut NmbEncoder, mode: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_provoking_vertex_mode(mode).map_err(e("provoking vertex mode"))?;
        Ok(true)
    })
}

/// SPI `setPrimitiveRestartEnabled:index:`: indexed strips restart at `index` (as Metal takes it for the index type).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_primitive_restart(encoder: *mut NmbEncoder, enabled: bool, index: u64) -> bool {
    guard(false, || {
        render(encoder)?.set_primitive_restart_enabled(enabled, index);
        Ok(true)
    })
}

/// SPI `setViewportTransformEnabled:`: the runtime accepts on (Metal's default) and refuses off.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_viewport_transform_enabled(encoder: *mut NmbEncoder, enabled: bool) -> bool {
    guard(false, || {
        render(encoder)?.set_viewport_transform_enabled(enabled).map_err(e("viewport transform"))?;
        Ok(true)
    })
}

/// SPI `setAlphaTestReferenceValue:`: the reference of a pipeline made with the private alpha test.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_alpha_test_reference(encoder: *mut NmbEncoder, value: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_alpha_test_reference_value(value).map_err(e("alpha test reference"))?;
        Ok(true)
    })
}

/// The runtime's window flip (`render/window_flip.rs`, runtime patch 0081): the frontend renders a pass whose colour attachment Apple's
/// GL renderer marked `yInvert` mirrored about its height, and states that height here (0 or less: no flip), so a GL fragment function
/// reads `gl_FragCoord.y`, `gl_PointCoord.y` and `dFdy` as Apple's unmirrored pass gives them.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_window_flip(encoder: *mut NmbEncoder, height: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_window_flip((height > 0.0).then_some(height)).map_err(e("window flip"))?;
        Ok(true)
    })
}

/// SPI `setColorResolveTexture:slice:depthPlane:level:atIndex:`: the attachment at `index` resolves into `texture` (null: nowhere) once
/// the pass ends; what the GL renderer's framebuffer blits do when source and destination are stored the same way up. (The frontend does
/// not answer the `yInvert:` form, so the renderer blits a flipped resolve with a draw.)
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_color_resolve_target(encoder: *mut NmbEncoder, texture: *mut NmbTexture, slice: u64, depth_plane: u64,
                                                      level: u64, index: u32) -> bool {
    guard(false, || {
        let target = optional(texture)?.map(|t| t.0.live().map(|t| t.clone())).transpose()?.map(|t| {
            let mut target = ResolveTarget::new(t);
            target.slice = slice;
            target.depth_plane = depth_plane;
            target.level = level;
            target
        });
        render(encoder)?.set_color_resolve_target(target, index).map_err(e("color resolve target"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_visibility_mode(encoder: *mut NmbEncoder, mode: u64, offset: u64) -> bool {
    guard(false, || {
        let mode = VisibilityResultMode::from_raw(mode).map_err(e("visibility result mode"))?;
        render(encoder)?.set_visibility_result_mode(mode, offset).map_err(e("visibility result mode"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_blend_color(encoder: *mut NmbEncoder, color: *const f32) -> bool {
    guard(false, || {
        if color.is_null() {
            return Err("null color".into());
        }
        // SAFETY: the header's four values.
        let c = unsafe { std::slice::from_raw_parts(color, 4) };
        render(encoder)?.set_blend_color(c[0], c[1], c[2], c[3]);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw(encoder: *mut NmbEncoder, primitive: u64, start: u32, count: u32, instances: u32, base_instance: u32)
                                  -> bool {
    guard(false, || {
        render(encoder)?.draw_primitives(raw::<PrimitiveType>(primitive, "primitive")?, start, count, instances, base_instance)
            .map_err(e("draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_render_draw_indexed(encoder: *mut NmbEncoder, primitive: u64, count: u32, index_type: u64, indices: *mut NmbBuffer,
                                          offset: u64, instances: u32, base_vertex: i32, base_instance: u32) -> bool {
    guard(false, || {
        render(encoder)?.draw_indexed_primitives(raw::<PrimitiveType>(primitive, "primitive")?, count,
                                                 raw::<IndexType>(index_type, "index type")?, &*get(indices)?.0.live()?, offset, instances,
                                                 base_vertex, base_instance).map_err(e("indexed draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw_indirect(encoder: *mut NmbEncoder, primitive: u64, indirect: *mut NmbBuffer,
                                           indirect_offset: u64) -> bool {
    guard(false, || {
        let primitive = DrawPrimitiveType::from_raw(primitive).map_err(e("primitive"))?;
        let indirect = get(indirect)?.0.live()?;
        render(encoder)?.draw_primitives_indirect(primitive, &indirect, indirect_offset).map_err(e("indirect draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_render_draw_indexed_indirect(encoder: *mut NmbEncoder, primitive: u64, index_type: u64, indices: *mut NmbBuffer,
                                                   index_offset: u64, indirect: *mut NmbBuffer, indirect_offset: u64) -> bool {
    guard(false, || {
        let primitive = DrawPrimitiveType::from_raw(primitive).map_err(e("primitive"))?;
        let index_type = raw::<IndexType>(index_type, "index type")?;
        let indices = get(indices)?.0.live()?;
        let indirect = get(indirect)?.0.live()?;
        render(encoder)?.draw_indexed_primitives_indirect(primitive, index_type, &indices, index_offset, &indirect, indirect_offset)
            .map_err(e("indexed indirect draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_memory_barrier_scope(encoder: *mut NmbEncoder, scope: u64, after_stages: u64, before_stages: u64) -> bool {
    guard(false, || {
        let scope = raw::<BarrierScope>(scope, "barrier scope")?;
        let after = raw::<RenderStages>(after_stages, "after stages")?;
        let before = raw::<RenderStages>(before_stages, "before stages")?;
        render(encoder)?.memory_barrier_with_scope(scope, after, before);
        Ok(true)
    })
}

/// `memoryBarrierWithResources:count:afterStages:beforeStages:` on a render encoder.
///
/// # Safety
/// `kinds` and `resources` point to `count` valid entries (kinds: 0 buffer, 1 texture, 2 ICB).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_render_memory_barrier_resources(encoder: *mut NmbEncoder, kinds: *const u32,
                                                             resources: *const *mut c_void, count: usize,
                                                             after_stages: u64, before_stages: u64) -> bool {
    guard(false, || {
        let after = raw::<RenderStages>(after_stages, "after stages")?;
        let before = raw::<RenderStages>(before_stages, "before stages")?;
        if count == 0 {
            return Ok(true);
        }
        if kinds.is_null() || resources.is_null() {
            return Err("null barrier resources".into());
        }
        enum Held<'a> {
            Buffer(crate::purge::Live<'a, Buffer>),
            Texture(crate::purge::Live<'a, Texture>),
            Icb(&'a IndirectCommandBuffer),
        }
        // SAFETY: the caller provides `count` entries in both arrays.
        let (kinds, resources) = unsafe {
            (std::slice::from_raw_parts(kinds, count), std::slice::from_raw_parts(resources, count))
        };
        let mut held = Vec::with_capacity(count);
        for (&kind, &ptr) in kinds.iter().zip(resources.iter()) {
            match kind {
                0 => held.push(Held::Buffer(get(ptr as *const NmbBuffer)?.0.live()?)),
                1 => held.push(Held::Texture(get(ptr as *const NmbTexture)?.0.slot()?)),
                2 => held.push(Held::Icb(&get(ptr as *const NmbIcb)?.0)),
                _ => return Err(format!("barrier resource kind {kind} is invalid")),
            }
        }
        let refs: Vec<ResourceRef<'_>> = held.iter().map(|item| match item {
            Held::Buffer(b) => ResourceRef::Buffer(b),
            Held::Texture(t) => ResourceRef::Texture(t),
            Held::Icb(i) => ResourceRef::IndirectCommandBuffer(i),
        }).collect();
        render(encoder)?.memory_barrier_with_resources(&refs, after, before).map_err(e("memory barrier with resources"))?;
        Ok(true)
    })
}

/// `setTessellationFactorBuffer:offset:instanceStride:`; a null buffer unsets it.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_tessellation_factor_buffer(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, offset: u64, instance_stride: u64)
                                                            -> bool {
    guard(false, || {
        let buffer = optional_buffer(buffer)?;
        render(encoder)?.set_tessellation_factor_buffer(buffer.as_deref(), offset, instance_stride).map_err(e("tessellation factor buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_tessellation_factor_scale(encoder: *mut NmbEncoder, scale: f32) -> bool {
    guard(false, || {
        render(encoder)?.set_tessellation_factor_scale(scale);
        Ok(true)
    })
}

fn optional_buffer<'a>(buffer: *mut NmbBuffer) -> Result<Option<crate::purge::Live<'a, Buffer>>, String> {
    if buffer.is_null() { Ok(None) } else { get(buffer)?.0.live().map(Some) }
}

/// The four patch draws: `indirect` null takes `patch_start`, `patch_count`, `instances` and `base_instance`, otherwise reads them from
/// it at `indirect_offset`; `control_points_index` null draws the patches' own control points, otherwise indexes them through it.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_render_draw_patches(encoder: *mut NmbEncoder, control_points: u32, patch_start: u32, patch_count: u32,
                                          patch_index: *mut NmbBuffer, patch_index_offset: u64, control_point_index: *mut NmbBuffer,
                                          control_point_index_offset: u64, instances: u32, base_instance: u32, indirect: *mut NmbBuffer,
                                          indirect_offset: u64) -> bool {
    guard(false, || {
        let r = render(encoder)?;
        let (patch_index, points, indirect) = (optional_buffer(patch_index)?, optional_buffer(control_point_index)?, optional_buffer(indirect)?);
        let patch_index = patch_index.as_deref();
        let result = match (points.as_deref(), indirect.as_deref()) {
            (None, None) => r.draw_patches(control_points, patch_start, patch_count, patch_index, patch_index_offset, instances, base_instance),
            (None, Some(indirect)) => r.draw_patches_indirect(control_points, patch_index, patch_index_offset, indirect, indirect_offset),
            (Some(points), None) => r.draw_indexed_patches(control_points, patch_start, patch_count, patch_index, patch_index_offset, points,
                                                           control_point_index_offset, instances, base_instance),
            (Some(points), Some(indirect)) => r.draw_indexed_patches_indirect(control_points, patch_index, patch_index_offset, points,
                                                                              control_point_index_offset, indirect, indirect_offset),
        };
        result.map_err(e("patch draw"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_copy_buffer(encoder: *mut NmbEncoder, source: *mut NmbBuffer, source_offset: u64, destination: *mut NmbBuffer,
                                       destination_offset: u64, size: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_buffer_to_buffer(&*get(source)?.0.live()?, source_offset, &*get(destination)?.0.live()?, destination_offset, size)
            .map_err(e("buffer copy"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_fill_buffer(encoder: *mut NmbEncoder, buffer: *mut NmbBuffer, start: u64, end: u64, value: u8) -> bool {
    guard(false, || {
        blit(encoder)?.fill_buffer(&*get(buffer)?.0.live()?, start..end, value).map_err(e("fill"))?;
        Ok(true)
    })
}

fn origin(v: *const u64) -> Result<Origin, String> {
    let v = triple(v)?;
    Ok(Origin::new(v[0], v[1], v[2]))
}

fn size(v: *const u64) -> Result<Size, String> {
    let v = triple(v)?;
    Ok(Size::new(v[0], v[1], v[2]))
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_copy_texture(encoder: *mut NmbEncoder, source: *mut NmbTexture, source_slice: u64, source_level: u64,
                                        source_origin: *const u64, extent: *const u64, destination: *mut NmbTexture,
                                        destination_slice: u64, destination_level: u64, destination_origin: *const u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_texture_to_texture(&*get(source)?.0.live()?, source_slice, source_level, origin(source_origin)?, size(extent)?,
                                                    &*get(destination)?.0.live()?, destination_slice, destination_level,
                                                    origin(destination_origin)?).map_err(e("texture copy"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_buffer_to_texture(encoder: *mut NmbEncoder, source: *mut NmbBuffer, offset: u64, bytes_per_row: u64,
                                             bytes_per_image: u64, extent: *const u64, destination: *mut NmbTexture, slice: u64,
                                             level: u64, destination_origin: *const u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_buffer_to_texture(&*get(source)?.0.live()?, offset, bytes_per_row, bytes_per_image, size(extent)?,
                                                   &*get(destination)?.0.live()?, slice, level, origin(destination_origin)?, BlitOption::None)
            .map_err(e("buffer to texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nmb_blit_texture_to_buffer(encoder: *mut NmbEncoder, source: *mut NmbTexture, slice: u64, level: u64,
                                             source_origin: *const u64, extent: *const u64, destination: *mut NmbBuffer, offset: u64,
                                             bytes_per_row: u64, bytes_per_image: u64) -> bool {
    guard(false, || {
        blit(encoder)?.copy_from_texture_to_buffer(&*get(source)?.0.live()?, slice, level, origin(source_origin)?, size(extent)?,
                                                   &*get(destination)?.0.live()?, offset, bytes_per_row, bytes_per_image, BlitOption::None)
            .map_err(e("texture to buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_blit_generate_mipmaps(encoder: *mut NmbEncoder, texture: *mut NmbTexture) -> bool {
    guard(false, || {
        blit(encoder)?.generate_mipmaps(&*get(texture)?.0.live()?).map_err(e("mipmaps"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view_swizzle(texture: *mut NmbTexture, format: u64, kind: u64, levels: *const u64, slices: *const u64,
                                               swizzle: u64) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let (tie, t) = (get(texture)?.0.tie(), get(texture)?.0.live()?);
        if levels.is_null() || slices.is_null() {
            return Err("null levels or slices".into());
        }
        // SAFETY: the header's two words each.
        let (l, s) = unsafe { (std::slice::from_raw_parts(levels, 2), std::slice::from_raw_parts(slices, 2)) };
        let ranges = (l[0]..l[0].checked_add(l[1]).ok_or("levels overflow")?, s[0]..s[0].checked_add(s[1]).ok_or("slices overflow")?);
        let channels = swizzle_of(swizzle)?.unwrap_or(TextureSwizzleChannels::DEFAULT);
        let view = t.new_texture_view_with_swizzle(raw::<PixelFormat>(format, "pixel format")?, raw::<TextureType>(kind, "texture type")?,
                                                   ranges.0, ranges.1, channels);
        Ok(boxed(NmbTexture(Resource::tied(view.map_err(e("texture view"))?, tie))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_make_aliasable(texture: *const NmbTexture) -> bool {
    guard(false, || {
        get(texture)?.0.live()?.make_aliasable().map_err(e("make aliasable"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_is_aliasable(texture: *const NmbTexture) -> bool {
    guard(false, || Ok(get(texture)?.0.live()?.is_aliasable()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_make_aliasable(buffer: *const NmbBuffer) -> bool {
    guard(false, || {
        get(buffer)?.0.live()?.make_aliasable().map_err(e("make aliasable"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_is_aliasable(buffer: *const NmbBuffer) -> bool {
    guard(false, || Ok(get(buffer)?.0.live()?.is_aliasable()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_count(function: *const NmbFunction) -> u32 {
    guard(0, || Ok(get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?.len() as u32))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_at(function: *const NmbFunction, at: u32, name: *mut c_char, capacity: usize, index: *mut u64,
                                           data_type: *mut u64, required: *mut bool) -> bool {
    guard(false, || {
        let constants = get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?;
        let (key, constant) = constants.iter().nth(at as usize).ok_or("no such constant")?;
        if name.is_null() || capacity == 0 || index.is_null() || data_type.is_null() || required.is_null() {
            return Err("null out".into());
        }
        let bytes = key.as_bytes();
        let n = bytes.len().min(capacity - 1);
        // SAFETY: the caller gives `capacity` bytes at `name` and one word at each other pointer.
        unsafe {
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), name as *mut u8, n);
            *name.add(n) = 0;
            *index = u64::from(constant.index());
            *data_type = u64::from(constant.data_type().as_raw());
            *required = constant.is_required();
        }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_constant_name_size(function: *const NmbFunction, at: u32) -> usize {
    guard(0, || {
        let constants = get(function)?.0.function_constants_dictionary().map_err(e("function constants"))?;
        Ok(constants.iter().nth(at as usize).ok_or("no such constant")?.0.len() + 1)
    })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_viewports(encoder: *mut NmbEncoder, values: *const f64, count: usize) -> bool {
    guard(false, || {
        if count == 0 || count > 16 || values.is_null() { return Err("invalid viewport array".into()); }
        let v = unsafe { std::slice::from_raw_parts(values, count * 6) };
        let viewports: Vec<_> = v.chunks_exact(6).map(|v| Viewport { origin_x:v[0], origin_y:v[1], width:v[2], height:v[3], znear:v[4], zfar:v[5] }).collect();
        render(encoder)?.set_viewports(&viewports).map_err(e("viewports"))?;
        Ok(true)
    })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_scissors(encoder: *mut NmbEncoder, values: *const u64, count: usize) -> bool {
    guard(false, || {
        if count == 0 || count > 16 || values.is_null() { return Err("invalid scissor array".into()); }
        let v = unsafe { std::slice::from_raw_parts(values, count * 4) };
        let rects: Vec<_> = v.chunks_exact(4).map(|v| ScissorRect::new(v[0],v[1],v[2],v[3])).collect();
        render(encoder)?.set_scissor_rects(&rects).map_err(e("scissor rectangles"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_allocated_size(texture: *const NmbTexture) -> u64 {
    guard(0, || Ok(get(texture)?.0.bytes()))
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_current_allocated_size(device: *const NmbDevice) -> u64 {
    guard(0, || {
        let w = get(device)?.0.work_counts();
        Ok(w.pooled_memory_bytes_live.saturating_add(w.empty_memory_bytes_live)
            .saturating_add(w.dedicated_memory_bytes_live).saturating_add(w.imported_memory_bytes_live))
    })
}

/// Set the link symbol while retaining the source definition and its constants.
///
/// # Safety
/// `name` is null or a readable, NUL-terminated UTF-8 string; `function` is live and exclusively borrowed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_set_specialized_name(function: *mut NmbFunction, name: *const c_char) -> bool {
    guard(false, || {
        let name = if name.is_null() { None } else { Some(unsafe { CStr::from_ptr(name) }.to_str().map_err(|_| "invalid function alias")?.to_string()) };
        let function = get_mut(function)?;
        function.0 = function.0.clone().with_specialized_name(name);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_queue_new_with_max_command_buffer_count(device: *mut NmbDevice, count: usize) -> *mut NmbQueue {
    guard(std::ptr::null_mut(), || {
        let queue = get(device)?.0.new_command_queue_with_max_command_buffer_count(count).map_err(e("command queue"))?;
        Ok(Box::into_raw(Box::new(NmbQueue(queue))))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_command_buffer_diagnostic_id(buffer: *const NmbCommandBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.0.diagnostic_id()))
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_gpu_diagnostic_hook(hook: extern "C" fn(u32,u64,u64,u64)) {
    metal2vulkan_runtime::stage_trace::set_diagnostic_hook(hook);
}


// ---- Argument encoders (MTLArgumentEncoder) ----------------------------------------------------------------------------------------
// The runtime's ArgumentEncoder (argument_encoder.rs) behind handles: made from a function's buffer index or from another encoder's
// nested buffer index; writes buffers, textures, samplers, pipeline states, indirect command buffers and constants into the argument
// buffer it is pointed at.
pub struct NmbArgumentEncoder(ArgumentEncoder);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_from_function(function: *mut NmbFunction, index: u32) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbArgumentEncoder(get(function)?.0.new_argument_encoder_with_buffer_index(index).map_err(e("argument encoder"))?)))
    })
}

/// One `MTLArgumentDescriptor` (`newArgumentEncoderWithArguments:`).
#[repr(C)]
pub struct NmbArgumentDescriptor {
    pub data_type: u64,
    pub index: u64,
    pub array_length: u64,
    pub access: u64,
    pub texture_type: u64,
    pub constant_block_alignment: u64,
}

/// `-[MTLDevice newArgumentEncoderWithArguments:]`: an encoder of the layout the descriptors give (WebGPU makes each bind group
/// layout's encoder so).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_argument_encoder_from_arguments(device: *mut NmbDevice, arguments: *const NmbArgumentDescriptor, count: usize)
    -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        let d = &get(device)?.0;
        if arguments.is_null() || count == 0 {
            return Err("no arguments".into());
        }
        // SAFETY: `count` descriptors (the caller's contract).
        let given = unsafe { std::slice::from_raw_parts(arguments, count) };
        let mut list = Vec::with_capacity(count);
        for a in given {
            let mut x = metal2vulkan::bind::ArgumentDescriptor::new(raw::<DataType>(a.data_type, "data type")?, a.index as u32);
            x.array_length = a.array_length as u32;
            x.access = raw::<metal2vulkan::metal::BindingAccess>(a.access, "binding access")?;
            x.texture_type = raw::<TextureType>(a.texture_type, "texture type")?;
            x.constant_block_alignment = a.constant_block_alignment as u32;
            list.push(x);
        }
        Ok(boxed(NmbArgumentEncoder(d.new_argument_encoder_with_arguments(&list).map_err(e("argument encoder"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_nested(encoder: *mut NmbArgumentEncoder, index: u32) -> *mut NmbArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(NmbArgumentEncoder(get(encoder)?.0.new_argument_encoder_for_buffer_at_index(index).map_err(e("nested argument encoder"))?)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_release(encoder: *mut NmbArgumentEncoder) {
    release(encoder)
}

/// [encoded length, alignment].
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_sizes(encoder: *const NmbArgumentEncoder, out: *mut u64) -> bool {
    guard(false, || {
        let a = &get(encoder)?.0;
        if out.is_null() {
            return Err("null out".into());
        }
        // SAFETY: two values.
        unsafe { *out = a.encoded_length(); *out.add(1) = a.alignment(); }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_argument_buffer(encoder: *mut NmbArgumentEncoder, buffer: *mut NmbBuffer, start_offset: u64,
                                                           element: u64) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|b| b.0.live()).transpose()?;
        get_mut(encoder)?.0.set_argument_buffer_start_offset_array_element(buffer.as_deref(), start_offset, element)
            .map_err(e("set argument buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_buffer(encoder: *mut NmbArgumentEncoder, buffer: *mut NmbBuffer, offset: u64, index: u32) -> bool {
    guard(false, || {
        let buffer = optional(buffer)?.map(|b| b.0.live()).transpose()?;
        get(encoder)?.0.set_buffer(buffer.as_deref(), offset, index).map_err(e("argument buffer: set buffer"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_texture(encoder: *mut NmbArgumentEncoder, texture: *mut NmbTexture, index: u32) -> bool {
    guard(false, || {
        let texture = optional(texture)?.map(|t| t.0.slot()).transpose()?;
        get(encoder)?.0.set_texture(texture.as_deref(), index).map_err(e("argument buffer: set texture"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_sampler(encoder: *mut NmbArgumentEncoder, sampler: *mut NmbSampler, index: u32) -> bool {
    guard(false, || {
        get(encoder)?.0.set_sampler_state(optional(sampler)?.map(|s| &s.0), index).map_err(e("argument buffer: set sampler"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_render_pipeline(encoder: *mut NmbArgumentEncoder, pipeline: *mut NmbRenderPipeline, index: u32) -> bool {
    guard(false, || {
        get(encoder)?.0.set_render_pipeline_state(optional(pipeline)?.map(|p| &p.0), index).map_err(e("argument buffer: set render pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_compute_pipeline(encoder: *mut NmbArgumentEncoder, pipeline: *mut NmbComputePipeline, index: u32) -> bool {
    guard(false, || {
        get(encoder)?.0.set_compute_pipeline_state(optional(pipeline)?.map(|p| &p.0), index).map_err(e("argument buffer: set compute pipeline"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_icb(encoder: *mut NmbArgumentEncoder, icb: *mut NmbIcb, index: u32) -> bool {
    guard(false, || {
        get(encoder)?.0.set_indirect_command_buffer(optional(icb)?.map(|i| &i.0), index).map_err(e("argument buffer: set ICB"))?;
        Ok(true)
    })
}

/// constantDataAtIndex: the CPU address of the constant (null on refusal).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_constant_data(encoder: *mut NmbArgumentEncoder, index: u32) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        Ok(get(encoder)?.0.constant_data(index).map_err(e("constant data"))?.as_ptr() as *mut c_void)
    })
}

// ---- Indirect command buffers (MTLIndirectCommandBuffer) ---------------------------------------------------------------------------
pub struct NmbIcb(IndirectCommandBuffer);

#[repr(C)]
pub struct NmbIcbDescriptor {
    pub command_types: u64,
    pub inherit_pipeline_state: u64,
    pub inherit_buffers: u64,
    pub max_vertex_buffers: u64,
    pub max_fragment_buffers: u64,
    pub max_kernel_buffers: u64,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_new(device: *mut NmbDevice, descriptor: *const NmbIcbDescriptor, max_count: u64, resource_options: u64) -> *mut NmbIcb {
    guard(std::ptr::null_mut(), || {
        let d = get(descriptor)?;
        let mut out = IndirectCommandBufferDescriptor::new();
        out.command_types = raw::<IndirectCommandType>(d.command_types, "indirect command types")?;
        out.inherit_pipeline_state = d.inherit_pipeline_state != 0;
        out.inherit_buffers = d.inherit_buffers != 0;
        out.max_vertex_buffer_bind_count = d.max_vertex_buffers as u32;
        out.max_fragment_buffer_bind_count = d.max_fragment_buffers as u32;
        out.max_kernel_buffer_bind_count = d.max_kernel_buffers as u32;
        let icb = get(device)?.0.new_indirect_command_buffer(&out, max_count, options(resource_options)?)
            .map_err(e("indirect command buffer"))?;
        Ok(boxed(NmbIcb(icb)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_release(icb: *mut NmbIcb) {
    release(icb)
}

/// [size, gpu resource id].
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_info(icb: *const NmbIcb, out: *mut u64) -> bool {
    guard(false, || {
        let i = &get(icb)?.0;
        if out.is_null() {
            return Err("null out".into());
        }
        // SAFETY: two values.
        unsafe { *out = i.size(); *out.add(1) = i.gpu_resource_id().0; }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_reset(icb: *mut NmbIcb, location: u64, length: u64) -> bool {
    guard(false, || {
        get(icb)?.0.reset_with_range(location..location + length).map_err(e("ICB reset"))?;
        Ok(true)
    })
}

/// One render command (index) of an ICB. op: 0 pipeline (pipeline), 1 vertex buffer (buffer, offset, index), 2 fragment buffer,
/// 3 draw (primitive, a=start, b=count, c=instances, d=base instance), 4 draw indexed (primitive, a=index count, b=index type,
/// buffer=index buffer, offset=index offset, c=instances, base_vertex, d=base instance), 5 reset, 6 set barrier, 7 clear barrier.
#[repr(C)]
pub struct NmbIcbCommand {
    pub op: u32,
    pub index: u32,
    pub pipeline: *mut c_void,
    pub buffer: *mut NmbBuffer,
    pub offset: u64,
    pub primitive: u64,
    pub a: u64,
    pub b: u64,
    pub c: u64,
    pub d: u64,
    pub base_vertex: i64,
    pub size: [u64; 6],
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_render_command(icb: *mut NmbIcb, at: u64, c: *const NmbIcbCommand) -> bool {
    guard(false, || {
        let c = get(c)?;
        let command = get(icb)?.0.indirect_render_command_at(at).map_err(e("ICB render command"))?;
        match c.op {
            0 => command.set_render_pipeline_state(&get(c.pipeline as *const NmbRenderPipeline)?.0),
            1 | 2 => {
                let buffer = optional(c.buffer)?.map(|b| b.0.live()).transpose()?;
                if c.op == 1 { command.set_vertex_buffer(buffer.as_deref(), c.offset, c.index) }
                else { command.set_fragment_buffer(buffer.as_deref(), c.offset, c.index) }
            }
            3 => command.draw_primitives(raw::<PrimitiveType>(c.primitive, "primitive")?, c.a, c.b, c.c, c.d),
            4 => {
                let buffer = get(c.buffer)?.0.live()?;
                command.draw_indexed_primitives(raw::<PrimitiveType>(c.primitive, "primitive")?, c.a, raw::<IndexType>(c.b, "index type")?,
                                                &buffer, c.offset, c.c, c.base_vertex, c.d)
            }
            5 => command.reset(),
            6 => command.set_barrier(),
            _ => command.clear_barrier(),
        }
        .map_err(e("ICB render command"))?;
        Ok(true)
    })
}

/// One compute command: op 0 pipeline, 1 kernel buffer (buffer, offset, index), 2 dispatch threadgroups (size[0..3] groups,
/// size[3..6] threads per group), 3 dispatch threads (size[0..3] threads, size[3..6] per group), 5 reset, 6/7 barrier.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_icb_compute_command(icb: *mut NmbIcb, at: u64, c: *const NmbIcbCommand) -> bool {
    guard(false, || {
        let c = get(c)?;
        let command = get(icb)?.0.indirect_compute_command_at(at).map_err(e("ICB compute command"))?;
        let (g, t) = (Size::new(c.size[0], c.size[1], c.size[2]), Size::new(c.size[3], c.size[4], c.size[5]));
        match c.op {
            0 => command.set_compute_pipeline_state(&get(c.pipeline as *const NmbComputePipeline)?.0),
            1 => {
                let buffer = optional(c.buffer)?.map(|b| b.0.live()).transpose()?;
                command.set_kernel_buffer(buffer.as_deref(), c.offset, c.index)
            }
            2 => command.concurrent_dispatch_threadgroups(g, t),
            3 => command.concurrent_dispatch_threads(g, t),
            5 => command.reset(),
            6 => command.set_barrier(),
            _ => command.clear_barrier(),
        }
        .map_err(e("ICB compute command"))?;
        Ok(true)
    })
}

/// executeCommandsInBuffer:withRange: on a render or compute encoder.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_execute_icb(encoder: *mut NmbEncoder, icb: *mut NmbIcb, location: u64, length: u64) -> bool {
    guard(false, || {
        let icb = &get(icb)?.0;
        match get_mut(encoder)? {
            NmbEncoder::Render(r) => r.execute_commands_in_buffer(icb, location..location + length),
            NmbEncoder::Compute(c) => c.execute_commands_in_buffer(icb, location..location + length),
            NmbEncoder::Blit(_) => return Err("executeCommandsInBuffer on a blit encoder".into()),
        }
        .map_err(e("execute ICB"))?;
        Ok(true)
    })
}

/// useResource:usage:[stages:]: kind 0 buffer, 1 texture, 2 ICB. The runtime makes the resource resident and orders the encoder's
/// later work after earlier writes to it (the frontend used to ignore the call, so a resource reached only through an argument
/// buffer or an ICB had neither).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_use_resource(encoder: *mut NmbEncoder, kind: u32, resource: *mut c_void, usage: u64, stages: u64) -> bool {
    guard(false, || {
        let usage = raw::<ResourceUsage>(usage, "resource usage")?;
        let use_on = |encoder: &mut NmbEncoder, r: ResourceRef<'_>| -> Result<(), String> {
            match encoder {
                NmbEncoder::Compute(c) => c.use_resource(r, usage),
                NmbEncoder::Render(e) => {
                    let stages = if stages == 0 { RenderStages::VERTEX.union(RenderStages::FRAGMENT) } else { raw::<RenderStages>(stages, "render stages")? };
                    e.use_resource(r, usage, stages)
                }
                NmbEncoder::Blit(_) => return Ok(()),
            }
            .map_err(e("use resource"))
        };
        let encoder = get_mut(encoder)?;
        match kind {
            0 => { let b = get(resource as *const NmbBuffer)?.0.live()?; use_on(encoder, ResourceRef::Buffer(&b))? }
            1 => { let t = get(resource as *const NmbTexture)?.0.slot()?; use_on(encoder, ResourceRef::Texture(&t))? }
            _ => use_on(encoder, ResourceRef::IndirectCommandBuffer(&get(resource as *const NmbIcb)?.0))?,
        }
        Ok(true)
    })
}

/// `useHeap:` / `useHeap:stages:`: registers the heap directly in `metal2vulkan-runtime`'s `Residency` tracker.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_use_heap(encoder: *mut NmbEncoder, heap: *mut NmbHeap, stages: u64) -> bool {
    guard(false, || {
        let heap = get(heap)?.0.live()?;
        match get_mut(encoder)? {
            NmbEncoder::Compute(c) => c.use_heap(&heap),
            NmbEncoder::Render(e) => {
                let stages = if stages == 0 {
                    RenderStages::VERTEX.union(RenderStages::FRAGMENT)
                } else {
                    raw::<RenderStages>(stages, "render stages")?
                };
                e.use_heap(&heap, stages)
            }
            NmbEncoder::Blit(_) => return Ok(true),
        }
        .map_err(e("use heap"))?;
        Ok(true)
    })
}

// ---- Additional binary functions, Function handles & Visible function tables -------------------------------------------------------

fn function_vec(functions: *const *mut NmbFunction, count: u64) -> Result<Vec<Function>, String> {
    if count == 0 {
        return Ok(Vec::new());
    }
    if functions.is_null() {
        return Err("null functions".into());
    }
    // SAFETY: the caller's contract: `count` live function handles.
    let handles = unsafe { std::slice::from_raw_parts(functions, usize::try_from(count).map_err(e("function count"))?) };
    handles.iter().map(|&f| Ok(get(f)?.0.clone())).collect()
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_add_binary_functions(
    pipeline: *const NmbComputePipeline,
    functions: *const *mut NmbFunction,
    count: u64,
) -> *mut NmbComputePipeline {
    guard(std::ptr::null_mut(), || {
        let added = function_vec(functions, count)?;
        let state = get(pipeline)?.0.new_compute_pipeline_state_with_additional_binary_functions(&added)
            .map_err(e("add compute binary functions"))?;
        Ok(boxed(NmbComputePipeline(state)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_add_binary_functions(
    pipeline: *const NmbRenderPipeline,
    vertex: *const *mut NmbFunction,
    vertex_count: u64,
    fragment: *const *mut NmbFunction,
    fragment_count: u64,
    tile: *const *mut NmbFunction,
    tile_count: u64,
) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let mut desc = RenderPipelineFunctionsDescriptor::new();
        desc.vertex_additional_binary_functions = function_vec(vertex, vertex_count)?;
        desc.fragment_additional_binary_functions = function_vec(fragment, fragment_count)?;
        desc.tile_additional_binary_functions = function_vec(tile, tile_count)?;
        let state = get(pipeline)?.0.new_render_pipeline_state_with_additional_binary_functions(&desc)
            .map_err(e("add render binary functions"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_function_handle(
    pipeline: *const NmbComputePipeline,
    function: *const NmbFunction,
) -> *mut NmbFunctionHandle {
    guard(std::ptr::null_mut(), || {
        let Some(handle) = get(pipeline)?.0.function_handle(&get(function)?.0).map_err(e("function handle"))? else {
            return Ok(std::ptr::null_mut());
        };
        Ok(boxed(NmbFunctionHandle(handle)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_function_handle(
    pipeline: *const NmbRenderPipeline,
    function: *const NmbFunction,
    stage: u64,
) -> *mut NmbFunctionHandle {
    guard(std::ptr::null_mut(), || {
        let stage = raw::<RenderStages>(stage, "render stage")?;
        let Some(handle) = get(pipeline)?.0.function_handle(&get(function)?.0, stage).map_err(e("render function handle"))? else {
            return Ok(std::ptr::null_mut());
        };
        Ok(boxed(NmbFunctionHandle(handle)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_handle_release(handle: *mut NmbFunctionHandle) {
    release(handle)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_handle_name(handle: *const NmbFunctionHandle, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(get(handle)?.0.name(), out, size)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_function_handle_equal(a: *const NmbFunctionHandle, b: *const NmbFunctionHandle) -> bool {
    guard(false, || Ok(get(a)?.0 == get(b)?.0))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_compute_pipeline_new_vft(pipeline: *const NmbComputePipeline, function_count: u64) -> *mut NmbVisibleFunctionTable {
    guard(std::ptr::null_mut(), || {
        let desc = VisibleFunctionTableDescriptor::new(function_count);
        let table = get(pipeline)?.0.new_visible_function_table(&desc).map_err(e("visible function table"))?;
        Ok(boxed(NmbVisibleFunctionTable(table)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_new_vft(
    pipeline: *const NmbRenderPipeline,
    function_count: u64,
    stage: u64,
) -> *mut NmbVisibleFunctionTable {
    guard(std::ptr::null_mut(), || {
        let stage = raw::<RenderStages>(stage, "render stage")?;
        let desc = VisibleFunctionTableDescriptor::new(function_count);
        let table = get(pipeline)?.0.new_visible_function_table(&desc, stage).map_err(e("render visible function table"))?;
        Ok(boxed(NmbVisibleFunctionTable(table)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_vft_release(table: *mut NmbVisibleFunctionTable) {
    release(table)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_vft_set_function(
    table: *const NmbVisibleFunctionTable,
    function: *const NmbFunctionHandle,
    index: u32,
) -> bool {
    guard(false, || {
        let handle = optional(function)?.map(|h| &h.0);
        get(table)?.0.set_function(handle, index).map_err(e("set visible function"))?;
        Ok(true)
    })
}

/// # Safety
/// `functions` holds `count` nullable `NmbFunctionHandle` pointers (or null if `count == 0`).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_vft_set_functions(
    table: *const NmbVisibleFunctionTable,
    functions: *const *const NmbFunctionHandle,
    count: usize,
    first: u32,
) -> bool {
    guard(false, || {
        if count == 0 {
            return Ok(true);
        }
        if functions.is_null() {
            return Err("null function handles".into());
        }
        // SAFETY: `count` pointers per caller contract.
        let slice = unsafe { std::slice::from_raw_parts(functions, count) };
        let mut refs = Vec::with_capacity(count);
        for &ptr in slice {
            refs.push(optional(ptr)?.map(|h| &h.0));
        }
        get(table)?.0.set_functions(&refs, first).map_err(e("set visible functions"))?;
        Ok(true)
    })
}

/// [gpu_resource_id, allocated_size].
#[unsafe(no_mangle)]
pub extern "C" fn nmb_vft_info(table: *const NmbVisibleFunctionTable, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null out".into());
        }
        let t = &get(table)?.0;
        // SAFETY: two writable words per header contract.
        unsafe {
            *out = t.gpu_resource_id().0;
            *out.add(1) = t.allocated_size();
        }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_vft(
    encoder: *mut NmbEncoder,
    stage: u32,
    table: *const NmbVisibleFunctionTable,
    index: u32,
) -> bool {
    guard(false, || {
        let table = optional(table)?.map(|t| &t.0);
        match (get_mut(encoder)?, stage) {
            (NmbEncoder::Compute(c), COMPUTE) => c.set_visible_function_table(table, index),
            (NmbEncoder::Render(r), VERTEX) => r.set_vertex_visible_function_table(table, index),
            (NmbEncoder::Render(r), FRAGMENT) => r.set_fragment_visible_function_table(table, index),
            (NmbEncoder::Render(r), TILE) => r.set_tile_visible_function_table(table, index),
            _ => return Err(bad_stage(stage)),
        }
        .map_err(e("set visible function table"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_argument_encoder_set_vft(
    encoder: *mut NmbArgumentEncoder,
    table: *const NmbVisibleFunctionTable,
    index: u32,
) -> bool {
    guard(false, || {
        get(encoder)?.0.set_visible_function_table(optional(table)?.map(|t| &t.0), index)
            .map_err(e("argument buffer: set visible function table"))?;
        Ok(true)
    })
}

// ---- Rasterization rate maps (MTLRasterizationRateMap) -----------------------------------------------------------------------------

#[repr(C)]
pub struct NmbRateMapLayer {
    pub horizontal: *const f32,
    pub horizontal_count: usize,
    pub vertical: *const f32,
    pub vertical_count: usize,
}

#[repr(C)]
pub struct NmbRateMapDescriptor {
    pub screen_width: u32,
    pub screen_height: u32,
    pub layers: *const NmbRateMapLayer,
    pub layer_count: usize,
    pub label: *const c_char,
    pub mutability: u64,
}

fn rate_map_descriptor(descriptor: *const NmbRateMapDescriptor) -> Result<RateMapDescriptor, String> {
    let d = get(descriptor)?;
    let mut out = RateMapDescriptor::new([d.screen_width, d.screen_height]);
    if !d.label.is_null() {
        // SAFETY: caller contract.
        out.label = Some(unsafe { CStr::from_ptr(d.label) }.to_string_lossy().into_owned());
    }
    if d.mutability != 0 {
        out.mutability = raw::<Mutability>(d.mutability, "rate map mutability")?;
    }
    if d.layer_count > 0 {
        if d.layers.is_null() {
            return Err("null rate map layers".into());
        }
        // SAFETY: `layer_count` layers per caller contract.
        let layers = unsafe { std::slice::from_raw_parts(d.layers, d.layer_count) };
        for layer in layers {
            let h = if layer.horizontal_count == 0 {
                Vec::new()
            } else if layer.horizontal.is_null() {
                return Err("null horizontal rate samples".into());
            } else {
                // SAFETY: `horizontal_count` floats per caller contract.
                unsafe { std::slice::from_raw_parts(layer.horizontal, layer.horizontal_count) }.to_vec()
            };
            let v = if layer.vertical_count == 0 {
                Vec::new()
            } else if layer.vertical.is_null() {
                return Err("null vertical rate samples".into());
            } else {
                // SAFETY: `vertical_count` floats per caller contract.
                unsafe { std::slice::from_raw_parts(layer.vertical, layer.vertical_count) }.to_vec()
            };
            out.layers.push(RateMapLayerDescriptor::new(h, v));
        }
    }
    Ok(out)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_new(device: *mut NmbDevice, descriptor: *const NmbRateMapDescriptor) -> *mut NmbRateMap {
    guard(std::ptr::null_mut(), || {
        let desc = rate_map_descriptor(descriptor)?;
        let map = get(device)?.0.new_rasterization_rate_map(&desc).map_err(e("rasterization rate map"))?;
        Ok(boxed(NmbRateMap(map)))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_release(map: *mut NmbRateMap) {
    release(map)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_reset(map: *const NmbRateMap, descriptor: *const NmbRateMapDescriptor) -> bool {
    guard(false, || {
        let desc = rate_map_descriptor(descriptor)?;
        get(map)?.0.reset_using_descriptor(&desc).map_err(e("reset rasterization rate map"))?;
        Ok(true)
    })
}

/// out: [screen_w, screen_h, screen_d, gran_w, gran_h, gran_d, layer_count, param_size, param_align].
#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_info(map: *const NmbRateMap, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null out".into());
        }
        let m = &get(map)?.0;
        let screen = m.screen_size();
        let gran = m.physical_granularity();
        let param = m.parameter_buffer_size_and_align();
        let values = [
            screen.width, screen.height, screen.depth,
            gran.width, gran.height, gran.depth,
            m.layer_count(), param.size, param.align,
        ];
        // SAFETY: nine writable words per header contract.
        unsafe { std::slice::from_raw_parts_mut(out, 9) }.copy_from_slice(&values);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_physical_size(map: *const NmbRateMap, layer: u64, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null out".into());
        }
        let s = get(map)?.0.physical_size_for_layer(layer);
        // SAFETY: three writable words per header contract.
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&[s.width, s.height, s.depth]);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_screen_to_physical(map: *const NmbRateMap, x: f32, y: f32, layer: u64, out: *mut f32) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null out".into());
        }
        let c = get(map)?.0.map_screen_to_physical_coordinates(Coordinate2D::new(x, y), layer)
            .map_err(e("map screen to physical"))?;
        // SAFETY: two writable floats per header contract.
        unsafe { *out = c.x; *out.add(1) = c.y; }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_physical_to_screen(map: *const NmbRateMap, x: f32, y: f32, layer: u64, out: *mut f32) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null out".into());
        }
        let c = get(map)?.0.map_physical_to_screen_coordinates(Coordinate2D::new(x, y), layer)
            .map_err(e("map physical to screen"))?;
        // SAFETY: two writable floats per header contract.
        unsafe { *out = c.x; *out.add(1) = c.y; }
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_rate_map_copy_parameters(map: *const NmbRateMap, buffer: *mut NmbBuffer, offset: u64) -> bool {
    guard(false, || {
        let buffer = get(buffer)?.0.live()?;
        get(map)?.0.copy_parameter_data_to_buffer(&buffer, offset).map_err(e("copy rate map parameters"))?;
        Ok(true)
    })
}

// ---- Mesh & object render pipelines (MTLMeshRenderPipelineDescriptor) and mesh draws -----------------------------------------------

#[repr(C)]
pub struct NmbMeshPipelineDescriptor {
    pub object: *mut NmbFunction,
    pub mesh: *mut NmbFunction,
    pub fragment: *mut NmbFunction,
    pub colors: [NmbColorAttachment; 8],
    pub depth_format: u64,
    pub stencil_format: u64,
    pub samples: u64,
    pub rasterization: u64,
    pub alpha_to_coverage: u64,
    pub alpha_to_one: u64,
    pub indirect: u64,
    pub max_threads_object: u64,
    pub max_threads_mesh: u64,
    pub max_groups_mesh_grid: u64,
    pub object_multiple_of_width: u64,
    pub mesh_multiple_of_width: u64,
    pub payload_memory_length: u64,
    pub max_vertex_amplification_count: u64,
    pub required_object_tg: [u64; 3],
    pub required_mesh_tg: [u64; 3],
    pub object_linked: *const *mut NmbFunction,
    pub object_linked_count: u64,
    pub object_private_linked: *const *mut NmbFunction,
    pub object_private_linked_count: u64,
    pub object_binary_linked: *const *mut NmbFunction,
    pub object_binary_linked_count: u64,
    pub mesh_linked: *const *mut NmbFunction,
    pub mesh_linked_count: u64,
    pub mesh_private_linked: *const *mut NmbFunction,
    pub mesh_private_linked_count: u64,
    pub mesh_binary_linked: *const *mut NmbFunction,
    pub mesh_binary_linked_count: u64,
    pub fragment_linked: *const *mut NmbFunction,
    pub fragment_linked_count: u64,
    pub fragment_private_linked: *const *mut NmbFunction,
    pub fragment_private_linked_count: u64,
    pub fragment_binary_linked: *const *mut NmbFunction,
    pub fragment_binary_linked_count: u64,
}

fn opt_tg_size(dims: [u64; 3], what: &'static str) -> Result<Option<[u32; 3]>, String> {
    if dims == [0, 0, 0] {
        return Ok(None);
    }
    Ok(Some([
        u32::try_from(dims[0]).map_err(e(what))?,
        u32::try_from(dims[1]).map_err(e(what))?,
        u32::try_from(dims[2]).map_err(e(what))?,
    ]))
}

fn mesh_descriptor(descriptor: *const NmbMeshPipelineDescriptor) -> Result<MeshPipelineDescriptor, String> {
    let d = get(descriptor)?;
    let stage_linked = |functions, count, private, private_count, binary, binary_count| -> Result<LinkedFunctions, String> {
        let mut linked = LinkedFunctions::new();
        linked.functions = linked_list(functions, count)?;
        linked.private_functions = linked_list(private, private_count)?;
        linked.binary_functions = linked_list(binary, binary_count)?;
        Ok(linked)
    };
    let mesh = get(d.mesh)?.0.function_descriptor().with_linked(stage_linked(
        d.mesh_linked, d.mesh_linked_count, d.mesh_private_linked, d.mesh_private_linked_count, d.mesh_binary_linked, d.mesh_binary_linked_count,
    )?);
    let mut out = MeshPipelineDescriptor::new(StageSource::Function(mesh));
    if !d.object.is_null() {
        let object = get(d.object)?.0.function_descriptor().with_linked(stage_linked(
            d.object_linked, d.object_linked_count, d.object_private_linked, d.object_private_linked_count, d.object_binary_linked,
            d.object_binary_linked_count,
        )?);
        out.object = Some(StageSource::Function(object));
    }
    if !d.fragment.is_null() {
        let fragment = get(d.fragment)?.0.function_descriptor().with_linked(stage_linked(
            d.fragment_linked, d.fragment_linked_count, d.fragment_private_linked, d.fragment_private_linked_count, d.fragment_binary_linked,
            d.fragment_binary_linked_count,
        )?);
        out.fragment = Some(StageSource::Function(fragment));
    }
    for (slot, c) in out.color_attachments.iter_mut().zip(d.colors.iter()) {
        if c.format == 0 {
            continue;
        }
        let mut a = ColorAttachmentDescriptor::new(raw::<PixelFormat>(c.format, "color format")?);
        a.write_mask = raw::<ColorWriteMask>(c.write_mask, "write mask")?;
        a.blending_enabled = c.blending != 0;
        a.source_rgb_blend_factor = raw::<BlendFactor>(c.source_rgb, "blend factor")?;
        a.destination_rgb_blend_factor = raw::<BlendFactor>(c.destination_rgb, "blend factor")?;
        a.rgb_blend_operation = raw::<BlendOperation>(c.rgb_operation, "blend operation")?;
        a.source_alpha_blend_factor = raw::<BlendFactor>(c.source_alpha, "blend factor")?;
        a.destination_alpha_blend_factor = raw::<BlendFactor>(c.destination_alpha, "blend factor")?;
        a.alpha_blend_operation = raw::<BlendOperation>(c.alpha_operation, "blend operation")?;
        *slot = Some(a);
    }
    out.depth_format = optional_format(d.depth_format)?;
    out.stencil_format = optional_format(d.stencil_format)?;
    out.raster_sample_count = d.samples.max(1) as u32;
    out.rasterization_enabled = d.rasterization != 0;
    out.alpha_to_coverage = d.alpha_to_coverage != 0;
    out.alpha_to_one = d.alpha_to_one != 0;
    out.support_indirect_command_buffers = d.indirect != 0;
    out.max_total_threads_per_object_threadgroup = if d.max_threads_object == 0 {
        None
    } else {
        Some(u32::try_from(d.max_threads_object).map_err(e("object max threads"))?)
    };
    out.max_total_threads_per_mesh_threadgroup = if d.max_threads_mesh == 0 {
        None
    } else {
        Some(u32::try_from(d.max_threads_mesh).map_err(e("mesh max threads"))?)
    };
    out.max_total_threadgroups_per_mesh_grid = if d.max_groups_mesh_grid == 0 {
        None
    } else {
        Some(u32::try_from(d.max_groups_mesh_grid).map_err(e("mesh max grid"))?)
    };
    out.object_threadgroup_size_is_multiple_of_thread_execution_width = d.object_multiple_of_width != 0;
    out.mesh_threadgroup_size_is_multiple_of_thread_execution_width = d.mesh_multiple_of_width != 0;
    out.payload_memory_length = if d.payload_memory_length == 0 {
        None
    } else {
        Some(u32::try_from(d.payload_memory_length).map_err(e("payload memory length"))?)
    };
    out.max_vertex_amplification_count = u32::try_from(d.max_vertex_amplification_count.max(1)).map_err(e("vertex amplification"))?;
    out.required_threads_per_object_threadgroup = opt_tg_size(d.required_object_tg, "required object threadgroup")?;
    out.required_threads_per_mesh_threadgroup = opt_tg_size(d.required_mesh_tg, "required mesh threadgroup")?;
    Ok(out)
}

/// # Safety
/// `options` is null or a valid record with a counted array of live archive handles.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_mesh_pipeline_new(
    device: *mut NmbDevice,
    descriptor: *const NmbMeshPipelineDescriptor,
    options: *const NmbPipelineOptions,
) -> *mut NmbRenderPipeline {
    guard(std::ptr::null_mut(), || {
        let resolved = unsafe { pipeline_options(options)? };
        let state = get(device)?.0.new_mesh_render_pipeline_state(&mesh_descriptor(descriptor)?, &resolved)
            .map_err(e("mesh pipeline"))?;
        Ok(boxed(NmbRenderPipeline(state)))
    })
}

/// Reflection of a mesh pipeline descriptor: `{"object":[...],"mesh":[...],"fragment":[...]}`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_mesh_pipeline_reflection(descriptor: *const NmbMeshPipelineDescriptor) -> *mut NmbReflection {
    guard(std::ptr::null_mut(), || {
        let budget = metal2vulkan::Budget::with_deadline(None);
        let reflection = mesh_descriptor(descriptor)?.reflection(&budget).map_err(e("mesh pipeline reflection"))?;
        let mut json = String::from("{");
        reflection_json::stage(&mut json, "object", reflection.object_bindings());
        json.push(',');
        reflection_json::stage(&mut json, "mesh", reflection.mesh_bindings());
        json.push(',');
        reflection_json::stage(&mut json, "fragment", reflection.fragment_bindings());
        json.push('}');
        reflection_handle(json)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_binary_archive_add_mesh(archive: *mut NmbBinaryArchive, descriptor: *const NmbMeshPipelineDescriptor) -> bool {
    guard(false, || {
        get(archive)?.0.add_mesh_render_pipeline_functions(&mesh_descriptor(descriptor)?).map_err(e("archive mesh pipeline"))?;
        Ok(true)
    })
}

/// `[max_obj_tg, max_mesh_tg, obj_exec_w, mesh_exec_w, max_mesh_grid, req_obj_w, req_obj_h, req_obj_d, req_mesh_w, req_mesh_h, req_mesh_d]`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_mesh_info(pipeline: *const NmbRenderPipeline, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null mesh info out".into());
        }
        let p = &get(pipeline)?.0;
        let ro = p.required_threads_per_object_threadgroup();
        let rm = p.required_threads_per_mesh_threadgroup();
        let values = [
            u64::from(p.max_total_threads_per_object_threadgroup()),
            u64::from(p.max_total_threads_per_mesh_threadgroup()),
            u64::from(p.object_thread_execution_width()),
            u64::from(p.mesh_thread_execution_width()),
            u64::from(p.max_total_threadgroups_per_mesh_grid()),
            ro.width, ro.height, ro.depth,
            rm.width, rm.height, rm.depth,
        ];
        // SAFETY: caller supplies 11 writable words per header contract.
        unsafe { std::slice::from_raw_parts_mut(out, 11) }.copy_from_slice(&values);
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_set_object_threadgroup_memory(encoder: *mut NmbEncoder, length: u32, index: u32) -> bool {
    guard(false, || {
        render(encoder)?.set_object_threadgroup_memory_length(length, index).map_err(e("object threadgroup memory"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw_mesh_threadgroups(
    encoder: *mut NmbEncoder,
    grid: *const u64,
    object_tg: *const u64,
    mesh_tg: *const u64,
) -> bool {
    guard(false, || {
        render(encoder)?
            .draw_mesh_threadgroups(size(grid)?, size(object_tg)?, size(mesh_tg)?)
            .map_err(e("draw mesh threadgroups"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw_mesh_threads(
    encoder: *mut NmbEncoder,
    threads: *const u64,
    object_tg: *const u64,
    mesh_tg: *const u64,
) -> bool {
    guard(false, || {
        render(encoder)?
            .draw_mesh_threads(size(threads)?, size(object_tg)?, size(mesh_tg)?)
            .map_err(e("draw mesh threads"))?;
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_draw_mesh_threadgroups_indirect(
    encoder: *mut NmbEncoder,
    indirect: *mut NmbBuffer,
    offset: u64,
    object_tg: *const u64,
    mesh_tg: *const u64,
) -> bool {
    guard(false, || {
        let indirect = get(indirect)?.0.live()?;
        render(encoder)?
            .draw_mesh_threadgroups_indirect(&indirect, offset, size(object_tg)?, size(mesh_tg)?)
            .map_err(e("draw mesh threadgroups indirect"))?;
        Ok(true)
    })
}

#[cfg(test)]
mod r39_wave1_tests {
    use super::*;

    #[test]
    fn containment_keeps_only_webkit_untrusted() {
        assert!(is_untrusted_web_process_name(b"com.apple.WebKit.WebContent"));
        assert!(is_untrusted_web_process_name(b"com.apple.WebKit.GPU"));
        assert!(is_untrusted_web_process_name(b"com.apple.WebKit.WebContent.CaptivePortal"));
        assert!(!is_untrusted_web_process_name(b"backboardd"));
        assert!(!is_untrusted_web_process_name(b"SpringBoard"));
        assert!(!is_untrusted_web_process_name(b"Preferences"));
        assert!(!is_untrusted_web_process_name(b"MobileSlideShow"));
        assert!(!is_untrusted_web_process_name(b"MobileSafari"));
        assert!(!is_untrusted_web_process_name(b"cameracaptured"));
        assert!(!is_untrusted_web_process_name(b"iconservicesagent"));
    }

    #[test]
    fn two_plane_surface_classification_excludes_single_plane_formats() {
        assert!(!format_uses_surface_two_planes(PixelFormat::R8Unorm));
        assert!(!format_uses_surface_two_planes(PixelFormat::RG8Unorm));
        assert!(!format_uses_surface_two_planes(PixelFormat::BGRA8Unorm));
        assert!(!format_uses_surface_two_planes(PixelFormat::RGBA16Float));
        assert!(format_uses_surface_two_planes(PixelFormat::YCBCR84202P));
        assert!(format_uses_surface_two_planes(PixelFormat::RGB84202P));
        assert!(format_uses_surface_two_planes(PixelFormat::RGB10A82PXR10));
    }

    #[test]
    fn ycbcr_matrix_attachment_mapping() {
        assert_eq!(SurfaceYCbCrMatrix::from_attachment("ITU_R_709_2"), SurfaceYCbCrMatrix::Itu709);
        assert_eq!(SurfaceYCbCrMatrix::from_attachment("ITU_R_601_4"), SurfaceYCbCrMatrix::Itu601);
        assert_eq!(SurfaceYCbCrMatrix::from_attachment("ITU_R_2020"), SurfaceYCbCrMatrix::Itu2020);
        assert_eq!(SurfaceYCbCrMatrix::from_attachment("SMPTE_240M_1995"), SurfaceYCbCrMatrix::Smpte240M);
    }
}
