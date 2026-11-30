// SPDX-License-Identifier: BSD-2-Clause-Patent
// Foreground-only bounded native workloads. No private APIs, policy overrides,
// network, user media, or forced GPU completion.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <AVFoundation/AVFoundation.h>
#import <stdatomic.h>
#import <os/log.h>

typedef NS_ENUM(NSInteger, BenchMode) { BenchStatic, BenchScroll, BenchCPU1, BenchCPU4, BenchMetal, BenchVideo };
static NSString *ModeName(BenchMode mode) {
    switch (mode) {
        case BenchStatic: return @"static";
        case BenchScroll: return @"ui-scroll";
        case BenchCPU1: return @"cpu-1";
        case BenchCPU4: return @"cpu-4";
        case BenchMetal: return @"metal-60";
        case BenchVideo: return @"video-1080p30";
    }
    return @"unknown";
}
static double Uptime(void) { return NSProcessInfo.processInfo.systemUptime; }

@interface BenchRun : NSObject {
@public
    atomic_bool stopping;
    atomic_uint_fast64_t work, completed, errors, checksum;
}
@property(nonatomic) BenchMode mode;
@property(nonatomic) double started, duration;
@property(nonatomic, strong) dispatch_group_t group;
@end
@implementation BenchRun
- (instancetype)init {
    if ((self = [super init])) {
        atomic_init(&stopping, false); atomic_init(&work, 0);
        atomic_init(&completed, 0); atomic_init(&errors, 0); atomic_init(&checksum, 0);
        _group = dispatch_group_create();
    }
    return self;
}
@end

// Deterministic matrix multiplication. Fold all outputs into the next block
// so that the optimizer cannot remove the repeated work.
static void CPUWorker(BenchRun *run, unsigned worker) {
    enum { N = 32 };
    float a[N][N], b[N][N], c[N][N];
    for (unsigned i = 0; i < N; ++i) for (unsigned j = 0; j < N; ++j) {
        a[i][j] = (float)((i * 19u + j * 11u + worker) % 47u) / 47.0f;
        b[i][j] = (float)((i * 13u + j * 7u + worker) % 43u) / 43.0f;
    }
    uint64_t blocks = 0, check = 0;
    while (!atomic_load_explicit(&run->stopping, memory_order_relaxed)) {
        // The foreground timer is the UI completion marker, but workers
        // must also stop on their own deadline if the main queue stalls.
        if ((blocks & 31u) == 0 && Uptime() >= run.started + run.duration) break;
        for (unsigned i = 0; i < N; ++i) for (unsigned j = 0; j < N; ++j) {
            float sum = 0;
            for (unsigned k = 0; k < N; ++k) sum += a[i][k] * b[k][j];
            c[i][j] = sum;
        }
        for (unsigned i = 0; i < N; ++i) for (unsigned j = 0; j < N; ++j) {
            float value = c[i][j] * 0.03125f;
            a[i][j] = (value + a[i][j]) * 0.5f;
            check += (uint32_t)(value * 65536.0f);
        }
        // Keep the deterministic block useful, changing a bounded input.
        // This prevents rapid convergence to an all-zero subnormal workload.
        a[blocks % N][(blocks / N) % N] = 0.5f + (float)(blocks % 31u) / 64.0f;
        ++blocks;
    }
    atomic_fetch_add(&run->work, blocks); atomic_fetch_add(&run->checksum, check);
}

@interface BenchRenderer : NSObject <MTKViewDelegate>
@property(nonatomic, strong) id<MTLCommandQueue> queue;
@property(nonatomic, strong) id<MTLRenderPipelineState> pipeline;
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic, strong) BenchRun *run;
- (instancetype)initWithView:(MTKView *)view error:(NSString **)failure;
@end
@implementation BenchRenderer
- (instancetype)initWithView:(MTKView *)view error:(NSString **)failure {
    if (!(self = [super init])) return nil;
    id<MTLDevice> device = view.device;
    if (!device) { *failure = @"No system Metal device"; return nil; }
    _queue = [device newCommandQueue];
    NSURL *url = [NSBundle.mainBundle URLForResource:@"default" withExtension:@"metallib"];
    NSError *error = nil;
    id<MTLLibrary> library = url ? [device newLibraryWithURL:url error:&error] : nil;
    id<MTLFunction> vertex = [library newFunctionWithName:@"bench_vertex"];
    id<MTLFunction> fragment = [library newFunctionWithName:@"bench_fragment"];
    if (!_queue || !vertex || !fragment) { *failure = @"Metal library/queue unavailable"; return nil; }
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vertex; desc.fragmentFunction = fragment;
    desc.colorAttachments[0].pixelFormat = view.colorPixelFormat;
    _pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!_pipeline) {
        *failure = [NSString stringWithFormat:@"Metal pipeline unavailable (%@/%ld)", error.domain ?: @"none", (long)error.code];
        return nil;
    }
    enum { W = 256, H = 256 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    _texture = [device newTextureWithDescriptor:td];
    if (!_texture) { *failure = @"Metal texture allocation failed"; return nil; }
    NSMutableData *data = [NSMutableData dataWithLength:W * H * 4];
    uint8_t *p = data.mutableBytes;
    for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
        *p++ = (uint8_t)((x + y) / 2); *p++ = (uint8_t)(x ^ y);
        *p++ = (uint8_t)(((x / 16 + y / 16) & 1) ? 190 : 60); *p++ = 255;
    }
    [_texture replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:data.bytes bytesPerRow:W * 4];
    return self;
}
- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size { (void)view; (void)size; }
- (void)drawInMTKView:(MTKView *)view {
    BenchRun *run = self.run;
    if (!run || atomic_load(&run->stopping) || Uptime() >= run.started + run.duration) return;
    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;
    id<CAMetalDrawable> drawable = view.currentDrawable;
    if (!pass || !drawable) { atomic_fetch_add(&run->errors, 1); return; }
    id<MTLCommandBuffer> cb = [self.queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!cb || !enc) { atomic_fetch_add(&run->errors, 1); return; }
    float phase = (float)(Uptime() - run.started);
    [enc setRenderPipelineState:self.pipeline];
    [enc setFragmentTexture:self.texture atIndex:0];
    [enc setFragmentBytes:&phase length:sizeof(phase) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    // Count the genuine native completion, not submission or a CPU fence.
    dispatch_group_enter(run.group);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status == MTLCommandBufferStatusCompleted) atomic_fetch_add(&run->completed, 1);
        else atomic_fetch_add(&run->errors, 1);
        dispatch_group_leave(run.group);
    }];
    atomic_fetch_add(&run->work, 1);
    [cb presentDrawable:drawable]; [cb commit];
}
@end

@interface BenchVideoView : UIView
@property(nonatomic, readonly) AVPlayerLayer *playerLayer;
@end
@implementation BenchVideoView
+ (Class)layerClass { return AVPlayerLayer.class; }
- (AVPlayerLayer *)playerLayer { return (AVPlayerLayer *)self.layer; }
@end

@interface BenchController : UIViewController <UITableViewDataSource>
@property(nonatomic, strong) UISegmentedControl *modeControl, *durationControl;
@property(nonatomic, strong) UIButton *startButton, *stopButton;
@property(nonatomic, strong) UILabel *status;
@property(nonatomic, strong) UIView *canvas;
@property(nonatomic, strong) UITableView *table;
@property(nonatomic, strong) CADisplayLink *link;
@property(nonatomic) double scrollDirection;
@property(nonatomic) CFTimeInterval previousTick;
@property(nonatomic, strong) MTKView *metalView;
@property(nonatomic, strong) BenchRenderer *renderer;
@property(nonatomic, strong) AVPlayer *player;
@property(nonatomic, strong) BenchVideoView *videoView;
@property(nonatomic, strong) AVPlayerItem *videoItem;
@property(nonatomic, strong) BenchRun *run;
@property(nonatomic, strong) NSString *unavailable;
@property(nonatomic) BOOL oldIdleTimer, preparing, finishing;
@property(nonatomic) NSUInteger generation;
@end

@implementation BenchController
- (void)viewDidLoad {
    [super viewDidLoad]; self.view.backgroundColor = UIColor.systemBackgroundColor;
    UILabel *title = [UILabel new]; title.text = @"日常功耗 · Native Power Bench";
    title.font = [UIFont preferredFontForTextStyle:UIFontTextStyleTitle2];
    _modeControl = [[UISegmentedControl alloc] initWithItems:@[@"静态", @"列表滑动", @"CPU 1", @"CPU 4", @"Metal", @"视频"]];
    _modeControl.selectedSegmentIndex = BenchStatic;
    [_modeControl addTarget:self action:@selector(modeChanged) forControlEvents:UIControlEventValueChanged];
    _durationControl = [[UISegmentedControl alloc] initWithItems:@[@"15 秒", @"30 秒", @"60 秒"]];
    _durationControl.selectedSegmentIndex = 2;
    _startButton = [UIButton buttonWithType:UIButtonTypeSystem]; [_startButton setTitle:@"开始 Start" forState:UIControlStateNormal];
    [_startButton addTarget:self action:@selector(start) forControlEvents:UIControlEventTouchUpInside];
    _stopButton = [UIButton buttonWithType:UIButtonTypeSystem]; [_stopButton setTitle:@"停止 Stop" forState:UIControlStateNormal];
    [_stopButton addTarget:self action:@selector(stop) forControlEvents:UIControlEventTouchUpInside]; _stopButton.enabled = NO;
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:@[_durationControl, _startButton, _stopButton]];
    buttons.axis = UILayoutConstraintAxisHorizontal; buttons.distribution = UIStackViewDistributionFillEqually; buttons.spacing = 16;
    _status = [UILabel new]; _status.numberOfLines = 3; _status.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular];
    // Keep controls' geometry constant. No per-second refresh in static mode.
    _canvas = [UIView new]; _canvas.clipsToBounds = YES;
    UIStackView *layout = [[UIStackView alloc] initWithArrangedSubviews:@[title, _modeControl, buttons, _status, _canvas]];
    layout.axis = UILayoutConstraintAxisVertical; layout.spacing = 12; layout.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:layout];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [layout.topAnchor constraintEqualToAnchor:safe.topAnchor constant:14], [layout.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-10],
        [layout.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16], [layout.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [_modeControl.heightAnchor constraintEqualToConstant:38], [buttons.heightAnchor constraintEqualToConstant:46],
        [_status.heightAnchor constraintEqualToConstant:62], [_canvas.heightAnchor constraintGreaterThanOrEqualToConstant:80],
    ]];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(willResign:) name:UIApplicationWillResignActiveNotification object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(thermalChanged:) name:NSProcessInfoThermalStateDidChangeNotification object:nil];
    [self modeChanged];
}
- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    if (_run) {
        atomic_store(&_run->stopping, true);
        UIApplication.sharedApplication.idleTimerDisabled = _oldIdleTimer;
    }
    [_link invalidate]; [_player pause]; _metalView.paused = YES; _metalView.delegate = nil;
}
- (void)fill:(UIView *)view {
    view.translatesAutoresizingMaskIntoConstraints = NO; [self.canvas addSubview:view];
    [NSLayoutConstraint activateConstraints:@[[view.leadingAnchor constraintEqualToAnchor:self.canvas.leadingAnchor], [view.trailingAnchor constraintEqualToAnchor:self.canvas.trailingAnchor], [view.topAnchor constraintEqualToAnchor:self.canvas.topAnchor], [view.bottomAnchor constraintEqualToAnchor:self.canvas.bottomAnchor]]];
}
- (void)removeContent {
    [self.player pause];
    if (self.videoItem) [[NSNotificationCenter defaultCenter] removeObserver:self name:nil object:self.videoItem];
    self.videoView.playerLayer.player = nil; self.player = nil; self.videoItem = nil; self.videoView = nil;
    self.metalView.paused = YES; self.metalView.delegate = nil; self.renderer = nil; self.metalView = nil; self.table = nil;
    for (UIView *v in self.canvas.subviews.copy) [v removeFromSuperview];
}
- (void)makeReadingTable {
    self.table = [[UITableView alloc] initWithFrame:CGRectZero style:UITableViewStylePlain];
    self.table.dataSource = self; self.table.rowHeight = 92; self.table.estimatedRowHeight = 0;
    self.table.alwaysBounceVertical = NO; self.table.scrollEnabled = NO;
    [self fill:self.table];
}
- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section { (void)table; (void)section; return 180; }
- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)path {
    UITableViewCell *cell = [table dequeueReusableCellWithIdentifier:@"reading"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"reading"];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    NSArray<NSString *> *subjects = @[@"实时日程与摘要", @"本地文档 · native layout", @"阅读与图文排版", @"系统通知 · Unicode", @"地图与旅行计划", @"设备电池与性能"];
    cell.textLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    cell.textLabel.text = [NSString stringWithFormat:@"%03ld · %@", (long)path.row + 1, subjects[(NSUInteger)path.row % subjects.count]];
    cell.detailTextLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline]; cell.detailTextLabel.numberOfLines = 2;
    cell.detailTextLabel.text = @"原生 UIKit 文字布局、复用列表与滚动。abcdefghijklmnopqrstuvwxyz 0123456789 中文排版。";
    cell.backgroundColor = path.row % 2 ? UIColor.secondarySystemBackgroundColor : UIColor.systemBackgroundColor;
    return cell;
}
- (void)modeChanged {
    if (self.run || self.preparing || self.finishing) return;
    [self removeContent]; self.unavailable = nil;
    BenchMode mode = (BenchMode)self.modeControl.selectedSegmentIndex;
    if (mode == BenchMetal) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device) {
            self.metalView = [[MTKView alloc] initWithFrame:CGRectZero device:device];
            self.metalView.colorPixelFormat = MTLPixelFormatBGRA8Unorm; self.metalView.clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1);
            self.metalView.framebufferOnly = YES; self.metalView.preferredFramesPerSecond = 60;
            self.metalView.enableSetNeedsDisplay = NO; self.metalView.paused = YES;
            NSString *failure = nil;
            self.renderer = [[BenchRenderer alloc] initWithView:self.metalView error:&failure];
            if (self.renderer) { self.metalView.delegate = self.renderer; [self fill:self.metalView]; }
            else self.unavailable = failure ?: @"Metal unavailable";
        } else self.unavailable = @"No system Metal device";
    } else if (mode == BenchVideo) {
        NSURL *url = [NSBundle.mainBundle URLForResource:@"bench-1080p30" withExtension:@"mp4"];
        if (!url) self.unavailable = @"Original local H.264 clip missing";
        else {
            self.videoItem = [AVPlayerItem playerItemWithURL:url]; self.player = [AVPlayer playerWithPlayerItem:self.videoItem];
            self.player.muted = YES; self.videoView = [BenchVideoView new]; self.videoView.backgroundColor = UIColor.blackColor;
            self.videoView.playerLayer.videoGravity = AVLayerVideoGravityResizeAspect; self.videoView.playerLayer.player = self.player; [self fill:self.videoView];
            [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(videoStall:) name:AVPlayerItemPlaybackStalledNotification object:self.videoItem];
            [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(videoFailed:) name:AVPlayerItemFailedToPlayToEndTimeNotification object:self.videoItem];
            [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(videoEnded:) name:AVPlayerItemDidPlayToEndTimeNotification object:self.videoItem];
        }
    } else [self makeReadingTable];
    self.startButton.enabled = self.unavailable == nil;
    self.status.text = self.unavailable ?: [NSString stringWithFormat:@"准备 %@ · 先固定系统亮度和方向", ModeName(mode)];
}
- (void)controlsRunning:(BOOL)running {
    self.modeControl.enabled = !running; self.durationControl.enabled = !running;
    self.startButton.enabled = !running && !self.unavailable; self.stopButton.enabled = running && !self.finishing;
}
- (void)start {
    if (self.run || self.preparing || self.finishing || self.unavailable) return;
    if (NSProcessInfo.processInfo.thermalState == NSProcessInfoThermalStateCritical) { self.status.text = @"系统原生热状态 Critical，等待冷却后再试。"; return; }
    BenchMode mode = (BenchMode)self.modeControl.selectedSegmentIndex;
    static const double durations[] = {15.0, 30.0, 60.0};
    NSInteger index = self.durationControl.selectedSegmentIndex;
    double duration = durations[(index >= 0 && index < 3) ? index : 2];
    if (mode == BenchVideo) {
        if (self.videoItem.status == AVPlayerItemStatusFailed) { self.status.text = @"原生 AVPlayerItem 准备失败"; return; }
        self.preparing = YES; [self controlsRunning:YES]; self.status.text = @"准备本地视频（不计入运行时间）";
        NSUInteger generation = ++self.generation; __weak typeof(self) weak = self;
        [self.player seekToTime:kCMTimeZero toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero completionHandler:^(BOOL finished) {
            dispatch_async(dispatch_get_main_queue(), ^{
                BenchController *owner = weak;
                if (!owner || !owner.preparing || owner.generation != generation) return;
                owner.preparing = NO;
                if (!finished) { owner.status.text = @"原生视频 seek 失败"; [owner controlsRunning:NO]; return; }
                [owner begin:mode duration:duration];
            });
        }];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            BenchController *owner = weak;
            if (owner.preparing && owner.generation == generation) [owner cancelPreparation:@"视频准备超时"];
        });
    } else [self begin:mode duration:duration];
}
- (void)cancelPreparation:(NSString *)reason {
    if (!self.preparing) return;
    self.preparing = NO; ++self.generation; [self.player pause];
    self.status.text = reason; [self controlsRunning:NO];
}
- (void)begin:(BenchMode)mode duration:(double)duration {
    BenchRun *run = [BenchRun new]; run.mode = mode; run.duration = duration; run.started = Uptime(); self.run = run;
    self.oldIdleTimer = UIApplication.sharedApplication.idleTimerDisabled;
    // Public app API, scoped to this requested run; restore at every exit.
    // No brightness, power governor or OPP changes.
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    [self controlsRunning:YES]; self.status.text = [NSString stringWithFormat:@"RUN %@ · %.0fs\n开始 uptime=%.3f；期间不刷新此标签。", ModeName(mode), duration, run.started];
    os_log(OS_LOG_DEFAULT, "ELDEN-POWER-BENCH begin mode=%{public}@ duration=%.0f uptime=%.3f", ModeName(mode), duration, run.started);
    if (mode == BenchScroll) {
        [self.table setContentOffset:CGPointZero animated:NO]; self.scrollDirection = 1; self.previousTick = 0;
        self.link = [CADisplayLink displayLinkWithTarget:self selector:@selector(scrollTick:)];
        [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    } else if (mode == BenchCPU1 || mode == BenchCPU4) {
        unsigned count = mode == BenchCPU1 ? 1u : 4u;
        for (unsigned i = 0; i < count; ++i)
            dispatch_group_async(run.group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ CPUWorker(run, i); });
    } else if (mode == BenchMetal) {
        self.renderer.run = run; self.metalView.paused = NO;
    } else if (mode == BenchVideo) [self.player play];
    __weak typeof(self) weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        BenchController *owner = weak;
        if (owner.run == run) [owner finish:@"duration reached"];
    });
}
- (void)scrollTick:(CADisplayLink *)link {
    BenchRun *run = self.run;
    if (!run || run.mode != BenchScroll || atomic_load(&run->stopping) || Uptime() >= run.started + run.duration) return;
    if (self.previousTick != 0) {
        const double dt = link.timestamp - self.previousTick;
        double y = self.table.contentOffset.y + dt * 900.0 * self.scrollDirection;
        double limit = MAX(0.0, self.table.contentSize.height - self.table.bounds.size.height);
        if (y >= limit) { y = limit; self.scrollDirection = -1; }
        if (y <= 0) { y = 0; self.scrollDirection = 1; }
        [self.table setContentOffset:CGPointMake(0, y) animated:NO]; atomic_fetch_add(&run->work, 1);
    }
    self.previousTick = link.timestamp;
}
- (void)stop { if (self.preparing) [self cancelPreparation:@"已取消准备"]; else [self finish:@"manual stop"]; }
- (void)willResign:(NSNotification *)note { (void)note; if (self.preparing) [self cancelPreparation:@"离开前台"]; else [self finish:@"foreground lost"]; }
- (void)thermalChanged:(NSNotification *)note {
    (void)note;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (NSProcessInfo.processInfo.thermalState == NSProcessInfoThermalStateCritical) {
            if (self.preparing) [self cancelPreparation:@"原生热状态 Critical"]; else [self finish:@"native critical thermal state"];
        }
    });
}
- (void)videoStall:(NSNotification *)note {
    (void)note; dispatch_async(dispatch_get_main_queue(), ^{
        BenchRun *run = self.run; if (run && run.mode == BenchVideo) atomic_fetch_add(&run->errors, 1);
    });
}
- (void)videoFailed:(NSNotification *)note {
    (void)note; dispatch_async(dispatch_get_main_queue(), ^{
        BenchRun *run = self.run; if (run && run.mode == BenchVideo) { atomic_fetch_add(&run->errors, 1); [self finish:@"native playback failed"]; }
    });
}
- (void)videoEnded:(NSNotification *)note {
    (void)note; dispatch_async(dispatch_get_main_queue(), ^{
        if (self.run && self.run.mode == BenchVideo) [self finish:@"local clip ended early"];
    });
}
- (void)finish:(NSString *)reason {
    BenchRun *run = self.run;
    if (!run || self.finishing || atomic_exchange(&run->stopping, true)) return;
    self.finishing = YES; self.stopButton.enabled = NO;
    [self.link invalidate]; self.link = nil; self.metalView.paused = YES; self.renderer.run = nil;
    double progress = 0;
    if (run.mode == BenchVideo) { [self.player pause]; progress = CMTimeGetSeconds(self.player.currentTime); }
    double ended = Uptime(); UIApplication.sharedApplication.idleTimerDisabled = self.oldIdleTimer;
    self.status.text = @"正在等待已提交的工作自然结束…"; __weak typeof(self) weak = self;
    // Never pretend a stalled native command has completed. Keep Start
    // disabled and show a bounded failure marker rather than hanging the
    // report invisibly. If the native group eventually drains, normal DONE
    // can still be inspected (with its real completion count).
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        BenchController *owner = weak;
        if (owner.run == run && owner.finishing) {
            owner.status.text = @"DRAIN TIMEOUT：未完成工作，不能验收/重启负载。\n等待真实完成或退出本测试 app。";
        }
    });
    dispatch_group_notify(run.group, dispatch_get_main_queue(), ^{
        BenchController *owner = weak; if (!owner) return;
        uint64_t work = atomic_load(&run->work), done = atomic_load(&run->completed), errors = atomic_load(&run->errors), check = atomic_load(&run->checksum);
        double elapsed = ended - run.started; NSString *detail = @"静态画面，无重复应用计时器";
        if (run.mode == BenchCPU1 || run.mode == BenchCPU4) detail = [NSString stringWithFormat:@"matrix blocks=%llu checksum=%llu", (unsigned long long)work, (unsigned long long)check];
        else if (run.mode == BenchScroll) detail = [NSString stringWithFormat:@"scroll callbacks=%llu (not panel FPS)", (unsigned long long)work];
        else if (run.mode == BenchMetal) detail = [NSString stringWithFormat:@"submitted=%llu completed=%llu errors=%llu", (unsigned long long)work, (unsigned long long)done, (unsigned long long)errors];
        else if (run.mode == BenchVideo) detail = [NSString stringWithFormat:@"media time=%.3fs stalls/errors=%llu", progress, (unsigned long long)errors];
        owner.status.text = [NSString stringWithFormat:@"DONE %@ · %.3fs · %@\nstart=%.3f end=%.3f\n%@", ModeName(run.mode), elapsed, reason, run.started, ended, detail];
        os_log(OS_LOG_DEFAULT, "ELDEN-POWER-BENCH end mode=%{public}@ elapsed=%.3f start=%.3f end=%.3f reason=%{public}@ %{public}@", ModeName(run.mode), elapsed, run.started, ended, reason, detail);
        owner.run = nil; owner.finishing = NO; [owner controlsRunning:NO];
    });
}
@end

@interface BenchScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation BenchScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session; (void)options;
    if (![scene isKindOfClass:UIWindowScene.class]) return;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [BenchController new]; [self.window makeKeyAndVisible];
}
@end
@interface BenchApp : UIResponder <UIApplicationDelegate> @end
@implementation BenchApp @end
int main(int argc, char *argv[]) { @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(BenchApp.class)); } }
